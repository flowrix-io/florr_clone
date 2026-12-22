// The offline build: the whole game in one page, with no server to reach.
//
// The same two programs as always -- server/main.cpp and client/main.cpp --
// but linked into ONE wasm and started together, so a single HTML file opened
// from disk is a complete game. Nothing here is a third implementation of
// anything: GameServer and App are the shipping objects, and they talk to each
// other over the same Listener/Dialer pair the network build uses. What is
// different is underneath them, and it is small:
//
//   * The transport. In a page, net/web_channel.cpp keeps an in-page listener
//     per port and resolves a connect() to 127.0.0.1 straight to it, handing
//     the two ends a pair of queues instead of a socket. The server listens on
//     its port as usual, the client dials as usual, and neither can tell.
//
//   * Who owns the loop. Both halves hand their step() to the browser: one
//     requestAnimationFrame callback steps the server, then the client. The
//     server first, so the input the client sent last frame is simulated
//     before this frame is drawn, and the snapshot that tick produced is what
//     this frame shows -- one frame of latency, the same as the loopback pair
//     would have on a native machine.
//
//   * Where the state goes. The page cannot write files, so the account
//     database is mirrored to browser storage by path (see client/web/persist.h
//     for why it cannot share the client's mount), restored before the server
//     opens it, and flushed when the page goes away. The client's settings and
//     session token use their own localStorage-backed mount, as the online
//     client does, under a prefix of their own.
//
//   * The font. The online page loads Ubuntu from Google Fonts; this one has
//     nowhere to load from, so it is the one build that embeds the face
//     itself (Ubuntu-Bold.ttf) and registers it with the document. The client
//     measures from the face's metrics compiled into it (face_metrics.h), as
//     the online one does: the same numbers as the face the canvas draws with.
//
// One thing this build offers that the others do not: an Admin toggle in
// Settings > Advanced. The server is in this page and the world is nobody
// else's, so the console is the player's to take -- and the alternative is
// hand-editing an account out of browser storage. It calls
// GameServer::setLocalAdmin directly, in-process, with the session token the
// page's own client was issued -- never with a name, so the grant lands on
// the account that client is signed into and nothing a player types can aim
// it. No message carries the grant, which is why the shipping server gains no
// way in from a socket.
//
// A scheduled `restart` is honoured the way a process restart would be: the
// page reloads. Everything that matters is in storage by then, and a reload
// is exactly "the same build, started fresh", which is what the command means.
//
// And one more thing only this build does: a petal or a mob designed in the
// skin studio can be added to the game (AppConfig::addCreation). The design's
// entry is checked against the content as it would load, kept in storage, and
// the page reloads; at every start, before either half reads its data, the
// kept entries are written into the in-memory petals.json and mobs.json. Both
// halves then load the designs as they load everything else -- every table
// sized for them, the sprites drawn, a mob's egg generated, and the two
// content hashes equal -- which adding them to a running registry could not
// promise. The shipped data stays the authority: a kept entry never replaces
// an entry the files already have.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <cstdio>
#include <cstdlib>
#include <string>

#include <emscripten.h>
#include <sys/stat.h>

#include "client/app.h"
#include "client/web/after_paint.h"
#include "client/web/boot.h"
#include "client/web/persist.h"
#include "server/game_server.h"
#include "shared/core/file.h"
#include "shared/game/config.h"
#include "shared/game/creation.h"

namespace {

/// The server's port. Only ever dialled from inside this page, so the number
/// is a convention rather than a choice; the client's Advanced Settings field
/// shows it, and retargeting that field at a real host still works.
constexpr std::uint16_t kPort = 2096;

/// Storage keys, under a prefix the online client never uses: a page served
/// from the same origin as the game must not present the other's session
/// token to a server that has never heard of it.
constexpr const char* kStoragePrefix = "flowrix-offline/";
constexpr const char* kSessionName = "session";
constexpr const char* kDatabaseName = "inventory.json";
/// The petals and mobs added to this page's game (CreationStore), beside the
/// session in the storage mount.
constexpr const char* kCreationsSuffix = "-creations";
/// Where a design is test-loaded before it is kept.
constexpr const char* kCreationCheckDirectory = "/creation-check";
/// How long "Add to game" leaves its chat line up before the page reloads.
constexpr double kCreationReloadDelayMillis = 1500.0;

/// The directory the database lives in. In memory: the page keeps it alive
/// through storage, not through the filesystem.
constexpr const char* kStateDirectory = "/state";

/// How often the database file is compared against what storage holds. The
/// server writes it every thirty seconds and on demand; a second later it is
/// in storage. The compare is one small read when nothing changed.
constexpr double kMirrorIntervalMillis = 1000.0;

/// The `/admin db` key, the same in every copy of this page. The online
/// server derives its key from its machine (server/admin_db_key.h) to prove an
/// admin also has the box; here the box is the player's own browser, and a
/// key derived from a per-browser secret would just be a different string to
/// dig out of the console on every install. Nobody has to dig this one out of
/// anything: because it is fixed, the server says it in `/admin db`'s usage
/// line and refusal and in the Admin-enabled confirmation, which a derived key
/// never is. Lowercase: keyMatches lowers what is typed, not the key.
constexpr const char* kAdminDbKey = "0ff1ce0ff1ce0ff1";

flix::GameServer* g_server = nullptr;
flix::App* g_app = nullptr;
std::string g_databasePath;
std::string g_databaseKey;
double g_nextMirrorMillis = 0;
/// The kept designs' file, "" without browser storage (nothing added would
/// outlive the reload that adds it).
std::string g_creationsPath;
/// When the page reloads to load a design just added, 0 for never.
double g_reloadAtMillis = 0;

/// Puts a message where the loading text was, for a start that failed. The
/// runtime hides that element when main() runs, so a failure has to unhide
/// it: stderr goes to the console, which nobody double-clicking a file reads.
// clang-format off
// Report the offline game's status.
// Time O(bytes), space O(bytes).
EM_JS(void, offline_report, (const char* textPtr), {
    const status = document.getElementById('loadingScreen');
    if (!status) return;
    status.hidden = false;
    status.textContent = UTF8ToString(textPtr);
});
// clang-format on

/// Registers one embedded face with the document, so the canvas draws the
/// same Ubuntu the client measures with. Loaded from the bytes directly:
/// there is no URL to give it, and none is needed.
// clang-format off
// Load a font for the offline client.
// Time O(bytes), space O(bytes).
EM_JS(void, offline_register_font, (const char* familyPtr, const char* weightPtr,
                                     const char* data, int size), {
    if (typeof FontFace === 'undefined' || !document.fonts) return;
    const family = UTF8ToString(familyPtr);
    const weight = UTF8ToString(weightPtr);
    const bytes = HEAPU8.slice(data, data + size);
    try {
        const face = new FontFace(family, bytes, { weight: weight });
        document.fonts.add(face);
        face.load().catch((e) => console.warn('[fonts] ' + family + ' ' + weight + ': ' + e));
    } catch (e) {
        console.warn('[fonts] ' + family + ' ' + weight + ': ' + e);
    }
});
// clang-format on

// clang-format off
// Reload the page.
// Time O(1), space O(1).
EM_JS(void, offline_reload, (), { location.reload(); });
// clang-format on

// Register a bundled font with the browser.
// Time O(bytes), space O(bytes).
void registerFont(const std::string& path, const char* weight) {
    std::string bytes;
    if (!flix::readFile(path, bytes)) {
        std::fprintf(stderr, "[fonts] %s is not in the embedded data\n", path.c_str());
        return;
    }
    offline_register_font("Ubuntu", weight, bytes.data(), static_cast<int>(bytes.size()));
}

// Copy the offline database to browser storage.
// Time O(bytes), space O(bytes).
void mirrorDatabase() {
    flix::web::mirrorFile(g_databaseKey, g_databasePath);
}

// Save text to a file.
// Time O(bytes), space O(bytes).
bool writeText(const std::string& path, const std::string& text) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) return false;
    const bool wrote = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    return std::fclose(file) == 0 && wrote;
}

/// Writes the kept designs into the data, before either half loads it. A
/// merge the loader would then refuse is undone, so no kept design can stop
/// the page from starting: the game starts without the designs instead.
/// Load saved designs into the offline game.
/// Time O(bytes + T), space O(bytes + S) (including parsing and content validation).
void applyStoredCreations() {
    if (g_creationsPath.empty()) return;
    std::string text;
    if (!flix::readFile(g_creationsPath, text) || text.empty()) return;
    const flix::CreationStore store = flix::CreationStore::parse(text);
    if (store.empty()) return;
    std::string petals, mobs, drops;
    flix::readFile("data/petals.json", petals);
    flix::readFile("data/mobs.json", mobs);
    flix::readFile("data/mob_drops.json", drops);
    std::string error;
    if (!flix::mergeCreations("data", store, error)) {
        std::fprintf(stderr, "[creations] %s; starting without them\n", error.c_str());
        return;
    }
    flix::ContentRegistry check;
    if (check.loadFiles("data/mobs.json", "data/petals.json", error)) {
        std::printf("[creations] added %zu petal(s) and %zu mob(s) designed in the studio\n",
                    store.petals.size(), store.mobs.size());
        return;
    }
    std::fprintf(stderr, "[creations] the added designs do not load (%s); starting without them\n",
                 error.c_str());
    writeText("data/petals.json", petals);
    writeText("data/mobs.json", mobs);
    if (!drops.empty()) writeText("data/mob_drops.json", drops);
}

/// AppConfig::addCreation. Everything is checked before anything is kept:
/// the id, then the whole content as it would load with the design in it.
/// Add the creation.
/// Time O(bytes + T), space O(bytes + S) (including parsing and content validation).
bool addCreation(const std::string& sessionToken, flix::SkinKind kind, const std::string& id,
                 const std::string& entryJson, std::string& message) {
    if (kind == flix::SkinKind::Skin) {
        message = "Only a petal or a mob can be added to the game.";
        return false;
    }
    const std::string noun = flix::skinKindName(kind);
    if (g_creationsPath.empty()) {
        message = "This browser gives the page no storage, so nothing added to its game would "
                  "outlive the reload that loads it.";
        return false;
    }
    if (g_reloadAtMillis > 0) {
        message = "Still adding the last one. The page is about to reload.";
        return false;
    }
    flix::Json entry;
    std::string error;
    if (!flix::Json::parse(entryJson, entry, error) || !entry.isObject()) {
        message = "That " + noun + " could not be read.";
        return false;
    }

    std::string text;
    flix::readFile(g_creationsPath, text);
    flix::CreationStore store = flix::CreationStore::parse(text);
    flix::Json& bucket = kind == flix::SkinKind::Mob ? store.mobs : store.petals;
    // One added before is replaced by its new version; anything else the game
    // has is its own, and a design may not take its name.
    if (!bucket.contains(id)) {
        if (const std::string refusal = flix::creationIdRefusal(kind, id); !refusal.empty()) {
            message = refusal;
            return false;
        }
        const flix::ContentRegistry& content = flix::content();
        const bool taken = kind == flix::SkinKind::Mob
                               ? content.mobIndex(id) != flix::kInvalidIndex ||
                                     content.petalIndex(id + "_egg") != flix::kInvalidIndex
                               : content.petalIndex(id) != flix::kInvalidIndex;
        if (taken) {
            message = "The game already has a " + noun + " called \"" + id + "\". Rename yours.";
            return false;
        }
    }

    // Loaded for real, in a scratch copy of the data with the design in it,
    // so a design the game would refuse is refused here rather than at the
    // next start.
    {
        flix::Json petalsDoc, mobsDoc;
        if (!flix::Json::parseFile("data/petals.json", petalsDoc, error) ||
            !flix::Json::parseFile("data/mobs.json", mobsDoc, error)) {
            message = "The game's data could not be read: " + error;
            return false;
        }
        (kind == flix::SkinKind::Mob ? mobsDoc : petalsDoc)[id] = entry;
        ::mkdir(kCreationCheckDirectory, 0777);
        const std::string petalsPath = std::string(kCreationCheckDirectory) + "/petals.json";
        const std::string mobsPath = std::string(kCreationCheckDirectory) + "/mobs.json";
        flix::ContentRegistry check;
        if (!petalsDoc.writeFile(petalsPath) || !mobsDoc.writeFile(mobsPath) ||
            !check.loadFiles(mobsPath, petalsPath, error)) {
            message = "That " + noun + " would not load: " + error;
            return false;
        }
    }

    bucket[id] = entry;
    if (!writeText(g_creationsPath, store.text())) {
        message = "The " + noun + " could not be saved to this browser's storage.";
        return false;
    }
    // One to try at once, put in the bag before the reload (the bag keeps any
    // id; the reload is what gives it a petal to be). A mob's is its egg, which
    // the loader makes for every mob.
    const std::string name = entry["name"].asString(id);
    const bool gave =
        g_server != nullptr &&
        g_server->grantLocalPetal(sessionToken, kind == flix::SkinKind::Mob ? id + "_egg" : id,
                                  flix::Rarity::Common, 1);
    message = "Added \"" + name + "\" to this game as " + id + ". " +
              (gave ? kind == flix::SkinKind::Mob ? "There is a " + name + " Egg in your bag. "
                                                  : "There is one in your bag. "
                    : std::string()) +
              "Reloading to load it...";
    g_reloadAtMillis = emscripten_get_now() + kCreationReloadDelayMillis;
    return true;
}

/// Everything the page would lose if it went away now. Called from the
/// pagehide handler, where there is no shutdown() coming: the tab is closing
/// or reloading, and the next frame will simply never be asked for.
/// Save the offline world and client settings.
/// Time O(bytes + T), space O(bytes + S) (including persistence).
void flushAll() {
    if (g_server) {
        g_server->persistAll();
        mirrorDatabase();
    }
    if (g_app) g_app->persist();
}

// Advance the main by one frame.
// Time O(tickCost + frameCost + T), space O(peakState) (including any scheduled save).
void frame(void*) {
    if (!g_server->step()) {
        // step() says no exactly once: a scheduled restart has fired, after
        // its warnings and the second it waits for them to leave. Everything
        // that survives a restart is put in storage, and the page starts over.
        g_server->shutdown();
        mirrorDatabase();
        if (g_app) g_app->persist();
        emscripten_cancel_main_loop();
        offline_reload();
        return;
    }

    const double now = emscripten_get_now();
    if (now >= g_nextMirrorMillis) {
        g_nextMirrorMillis = now + kMirrorIntervalMillis;
        mirrorDatabase();
    }

    if (g_app && !g_app->step()) {
        g_app->shutdown();
        g_app = nullptr;
        emscripten_cancel_main_loop();
        return;
    }

    // A design was added: the page starts again with it in the data. The
    // database first, with the petal just given in it.
    if (g_reloadAtMillis > 0 && emscripten_get_now() >= g_reloadAtMillis) {
        flushAll();
        emscripten_cancel_main_loop();
        offline_reload();
    }
}

flix::AppConfig g_clientConfig;

/// Starts both halves, once the loader has been painted.
/// Start the game.
/// Time O(contentBytes + T), space O(contentBytes + S) (including client and server setup).
void startGame() {
    flix::AppConfig& clientConfig = g_clientConfig;

    // Storage first, before either half opens a file. Without it -- a private
    // window, cookies blocked -- both still run; they just forget, exactly as
    // the online client does. The database is restored by path (see above)
    // and lands in the directory the server is then pointed at.
    const bool stored = flix::web::mountStorage({kSessionName, std::string(kSessionName) + "-settings",
                                                 std::string(kSessionName) + "-skin-draft",
                                                 std::string(kSessionName) + kCreationsSuffix,
                                                 flix::web::kBootPathName, flix::web::kBootScriptName},
                                                kStoragePrefix);
    ::mkdir(kStateDirectory, 0777);
    g_databasePath = std::string(kStateDirectory) + "/" + kDatabaseName;
    g_databaseKey = std::string(kStoragePrefix) + kDatabaseName;
    if (!stored) {
        std::fprintf(stderr, "[persist] no browser storage: progress will not survive a reload\n");
    } else if (!flix::web::restoreFile(g_databaseKey, g_databasePath)) {
        std::printf("[persist] no saved database; starting a new world\n");
    }
    // Before the server loads its content, and so before the client does.
    if (stored) {
        g_creationsPath =
            std::string(flix::web::kStorageDirectory) + "/" + kSessionName + kCreationsSuffix;
    }
    applyStoredCreations();

    // Leaked deliberately, both of them: main() returns as soon as the frame
    // callback is registered and they have to outlive it. The tab going away
    // is the process exit here.
    flix::ServerConfig serverConfig;
    serverConfig.port = kPort;
    serverConfig.dataDir = "data";
    serverConfig.databasePath = g_databasePath;
    serverConfig.fixedAdminDbKey = kAdminDbKey;
    g_server = new flix::GameServer();
    std::string error;
    if (!g_server->start(serverConfig, error)) {
        std::fprintf(stderr, "could not start the server: %s\n", error.c_str());
        offline_report(("could not start the server: " + error).c_str());
        return;
    }

    // Before the client's first frame, which is set in this face.
    registerFont("data/Ubuntu-Bold.ttf", "700");

    clientConfig.host = "127.0.0.1";
    clientConfig.port = kPort;
    clientConfig.dataDir = "data";
    // The one thing this build can do that a client dialling a real server
    // cannot: toggle its own player's admin console. The server is in this
    // page, the world is nobody else's, and the alternative is hand-editing
    // the account out of browser storage. Settings > Advanced draws the button
    // because this hook is set; no message carries the grant, so there is
    // nothing here for a network build to reach. The client hands over its
    // session token, which the server resolves to the account itself.
    // Set the admin.
    // Callback time O(1), space O(1).
    clientConfig.setAdmin = [](const std::string& sessionToken, bool enabled) {
        return g_server != nullptr && g_server->setLocalAdmin(sessionToken, enabled);
    };
    // The other thing only this build can do: put a design from the skin
    // studio into its own game. As with the admin toggle, no message carries
    // it; the account credited is the session token's.
    clientConfig.addCreation = addCreation;
    if (stored) {
        clientConfig.sessionFile = std::string(flix::web::kStorageDirectory) + "/" + kSessionName;
    }
    if (!g_app->start(clientConfig, error)) {
        std::fprintf(stderr, "could not start the client: %s\n", error.c_str());
        offline_report(("could not start the client: " + error).c_str());
        return;
    }

    flix::web::onPageHide(flushAll);
    emscripten_set_main_loop_arg(frame, nullptr,
                                 // 0: requestAnimationFrame, the browser's own vsync.
                                 0,
                                 // 0: main() has nothing left to do, so there is no
                                 // stack to preserve by simulating a loop.
                                 0);
}

} // namespace

// Start the offline game.
// Time O(setup + frames * frameCost), space O(state) (over the session).
int main(int argc, char** argv) {
    // The page forwards the handful of client switches the online shell does,
    // for the same scripted runs; the rest of the client's options describe a
    // window or a screenshot and mean nothing in a tab.
    flix::AppConfig& clientConfig = g_clientConfig;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        // Read the next value.
        // Callback time O(1), space O(1).
        const auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--stats")
            clientConfig.showStats = true;
        else if (arg == "--lobby")
            clientConfig.autoJoin = false;
        else if (arg == "--user")
            clientConfig.autoUsername = next("--user");
        else if (arg == "--password")
            clientConfig.autoPassword = next("--password");
        else if (arg == "--chat")
            clientConfig.seedChat.push_back(next("--chat"));
        else {
            std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
            return 2;
        }
    }

    // Leaked deliberately, like the server: see startGame().
    g_app = new flix::App();
    std::string error;
    if (!g_app->openWindow(clientConfig, error)) {
        std::fprintf(stderr, "could not start the client: %s\n", error.c_str());
        offline_report(("could not start the client: " + error).c_str());
        return 1;
    }
    flix::web::afterPaint(startGame);
    return 0;
}
