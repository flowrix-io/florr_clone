// Window, network and session lifetime. The frame loop lives in app_frame.cpp.
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/render/art_cache.h"
#ifdef __EMSCRIPTEN__
#include <emscripten/heap.h>
#include <emscripten/em_asm.h>
#include <emscripten/html5.h>
#endif
#include "client/app.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <utility>

#include "client/app_internal.h"
#include "client/console_log.h"
#include "client/ease.h"
#include "client/interpolation.h"
#include "client/ui/draw.h"
#include "client/ui/item_tile.h"
#include "client/ui/text.h"
#ifdef __EMSCRIPTEN__
#include "client/ui/text_atlas.h"
#endif
#include "client/ui/text_input.h"
#include "client/ui/touch_scroll.h"
#include "client/web/boot.h"
#include "client/web/reload.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"

namespace flix {

using namespace flix::ui;

namespace {

// Limit the backing canvas on large displays in 5% resolution steps.
constexpr double kMaxBackingPixels = 4.0e6;
/// JavaScript's `toFixed(2)`, for the stats overlay's frame time.
/// Get two decimals.
/// Time O(bytes), space O(bytes).
std::string twoDecimals(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.2f", value);
    return buffer;
}

// Get one decimal.
// Time O(bytes), space O(bytes).
std::string oneDecimal(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.1f", value);
    return buffer;
}

// Format the bytes.
// Time O(bytes), space O(bytes).
std::string formatBytes(double bytes) {
    char buffer[32];
    if (bytes < 1024.0) {
        std::snprintf(buffer, sizeof buffer, "%d B", static_cast<int>(bytes));
    } else if (bytes < 1024.0 * 1024.0) {
        std::snprintf(buffer, sizeof buffer, "%.1f KB", bytes / 1024.0);
    } else {
        std::snprintf(buffer, sizeof buffer, "%.1f MB", bytes / (1024.0 * 1024.0));
    }
    return buffer;
}

} // namespace

// Limit the render scale.
// Time O(1), space O(1).
double App::cappedRenderScale(const Window& window, double chosen) {
#ifdef __EMSCRIPTEN__
    // Read the same CSS box as Window::pump(). Undoing the scale on the
    // rounded backing dimensions can alternate between two caps forever
    // (e.g. 80% and 85% at 1680 x 824 on a 2x display).
    double width = 0.0, height = 0.0;
    if (emscripten_get_element_css_size("#canvas", &width, &height) != EMSCRIPTEN_RESULT_SUCCESS ||
        !(width > 0.0 && height > 0.0)) {
        return window.renderScale();
    }
    const double ratio = emscripten_get_device_pixel_ratio();
    const double dpr = ratio > 0.0 ? ratio : 1.0;
    const double full = width * dpr * height * dpr;
#else
    const double current = window.renderScale();
    const double backing =
        static_cast<double>(window.pixelWidth()) * static_cast<double>(window.pixelHeight());
    if (!(current > 0.0) || !(backing > 0.0)) return chosen;
    const double full = backing / (current * current);
#endif
    if (full <= kMaxBackingPixels) return chosen;
    const double cap = std::floor(std::sqrt(kMaxBackingPixels / full) * 20.0) / 20.0;
    return std::clamp(std::min(chosen, cap), 0.25, 1.0);
}

// Initialize the game client.
// Time O(1), space O(1).
App::App() = default;
// Release client resources.
// Time O(1), space O(1).
App::~App() = default;

// Open the window.
// Time O(bytes), space O(bytes).
bool App::openWindow(const AppConfig& config, std::string& errorOut) {
    if (window_.isOpen()) return true;
    // A run that writes its frame to a file is a test, and a window flashing
    // up over whatever the person is doing for each one is all it would add.
    // Hidden, the real cursor cannot steer the flower or land a scripted
    // click somewhere else either. A bare --frames run stays visible: it is
    // the frame-cost benchmark, and presenting is part of the cost.
    const bool showWindow = config.screenshotPath.empty();
    if (!window_.open(config.windowWidth, config.windowHeight, "flowrix.sussybite.dev", errorOut,
                      showWindow)) {
        return false;
    }
    // Drops what an extension or injected script adds to the page from here
    // on. Not under a boot script: its tools build their own elements as they
    // go, and it already runs with the page's whole trust.
    window_.setTitle("flowrix.sussybite.dev");
    window_.setTitleBar(TitleBar::System);
    window_.setDomGuard(web::bootedThrough().empty());
    return true;
}

// Start the client and load its resources.
// Time O(contentBytes + T), space O(contentBytes + S) (including resource loading).
bool App::start(const AppConfig& config, std::string& errorOut) {
    config_ = config;

    // Without this every text call silently draws nothing, which looks like a
    // layout bug rather than a missing font.
    if (!Fonts::init(config.dataDir, errorOut)) {
        errorOut = "no usable font: " + errorOut;
        return false;
    }

    if (!loadContent(config.dataDir, errorOut)) return false;
    if (!sprites_.build(content(), config.dataDir)) {
        errorOut = "could not compile sprite artwork";
        return false;
    }
    for (const std::string& warning : sprites_.warnings()) {
        clientLog(LogLevel::Warning, "[sprites] %s", warning.c_str());
    }

    if (!openWindow(config, errorOut)) return false;
    // Everything below draws in design units, not pixels. Set before the
    // first frame, because the camera's viewport and every panel's layout are
    // read straight off window_.width()/height().
    window_.setDesignSize(kDesignWidth, kDesignHeight);
    window_.setInputGuard(config.inputGuard);
    coarsePointer_ = window_.coarsePointer();

    renderer_.setContent(&content());
    // So a ring laid out around a moon is smoothed around the moon.
    net_.view().setContent(&content());
    renderer_.setSprites(&sprites_);
    // The published skins, for the flowers wearing them. NetClient owns the
    // list and adds to it as skins arrive (the worn one at sign-in, the ones on
    // flowers in view, Browse pages, publishes) and drops one on SkinDeleted, so
    // the renderer holds the container and looks a wearer up per frame rather
    // than caching a resolved pointer that a takedown would dangle.
    renderer_.setSkinCatalog(&net_.skinCatalog());
    // What each flower was last heard saying, for the bubbles over their
    // heads. Owned by NetClient for the same reason the catalog is: the lines
    // arrive on the socket, and the renderer reads the live list per frame.
    renderer_.setChatBubbles(&net_.chatBubbles());
    // The mana bar under the local flower is drawn from the snapshot's self
    // block, not from a replicated body: mana is the viewer's own and is on
    // the wire for nobody else. Bound once -- the view owns the state and
    // outlives every frame that reads it.
    renderer_.setSelfState(&net_.view().self());
    // The viewer's talents, so every item tile -- bar, inventory, drop, shop
    // -- shows the copies the viewer's Duplicator would give a stack. Bound
    // once for the same reason: each new profile is moved into the same
    // object, so the address holds.
    ui::setViewerSkills(&net_.profile().skills);
    // NetClient keeps this object alive for the entire connection and replaces
    // its grid with the server's authoritative one when a game is joined.
    renderer_.setTerrain(&net_.terrain());
    // Every staged map, by realm: the TILE ART the renderer paints the world
    // with, plus the annotations -- teleporter pads, the rarity glow's bands.
    // A pointer to a member that is filled a few lines down: the renderer
    // reads it per frame, never now.
    renderer_.setWorldMaps(&worldMaps_);
    renderer_.setAdminArenaMap(&net_.adminArenaMap(), &net_.adminArenaRevision());
    // The same maps the renderer draws from, for their collision shapes: the
    // wire's grid is the coarse view, the file is the exact geometry. A realm
    // with no map here falls back to whole-cell collision, which is
    // conservative -- see NetClient::installLocalCollision.
    net_.setWorldMaps(&worldMaps_);
    net_.contentHash = content().contentHash();

    // The client reads the maps for what they MEAN, what they LOOK LIKE, and
    // the SHAPES their tiles collide with; what is solid is still the server's
    // answer. The coarse grid arrives over the wire, authoritative, and a
    // second copy off disk would be a second answer about which cells block --
    // so no Terrain is passed here, and NetClient installs the shapes for the
    // realm it is dropped into on top of the grid it was sent (net_.
    // setWorldMaps above). Maps it cannot read cost the picker its choices, the
    // world its art and the client its exact edges, not its start.
    std::string mapWarning;
    if (!worldMaps_.load(config.dataDir, nullptr, mapWarning)) {
        clientLog(LogLevel::Warning, "[map] %s; the spawn picker will offer the default only",
                  mapWarning.c_str());
    }
    // Everything the picker can name: the generated realms that have
    // no map file, and then every pickable player spawn rectangle a map
    // draws -- which is how a second map is reachable without walking to a
    // teleporter first. pickerTabs() files these under one tab per biome.
    spawnChoices_.push_back(SpawnChoice{kMazeSpawnChoice, "Maze", 0x573D80u, Realm::Maze, -1, {}, {}});
    // The Custom mode: a PVP disc of the skin studio's mob designs.
    spawnChoices_.push_back(
        SpawnChoice{kCustomSpawnChoice, "Custom", 0x00ffffu, kCustomRealm, -1, {}, {}});
    spawnChoices_.push_back(
        SpawnChoice{kTrialsSpawnChoice, "Trial Grounds", 0x8A63D2u, kWavesRealm, -1, {}, {}});
    spawnChoices_.push_back(SpawnChoice{
        kAdminArenaSpawnChoice, "Admin Arena", 0xFFB020u, kAdminArenaRealm, -1, {}, "admin_arena"});
    for (const SpawnChoice& choice : worldMaps_.spawnChoices())
        spawnChoices_.push_back(choice);

    // Keep admin-only designs and generated eggs out of the lobby backdrop.
    for (std::uint16_t i = 0; i < content().petalCount(); ++i) {
        const PetalConfig& petal = content().petal(i);
        if (petal.isAdminPetal) continue;
        const std::string& id = petal.id;
        if (id.size() >= 4 && id.compare(id.size() - 4, 4, "_egg") == 0) continue;
        titlePetalTypes_.push_back(i);
    }

    // Start Advanced Settings at the current server address.
    serverField_ = config_.host + ":" + std::to_string(config_.port);

    // Seeded from the clock, not a constant: this stream also mints guest
    // credentials, and a fixed seed would hand two clients started together
    // the same account name and the same password.
    titleRng_.reseed(static_cast<std::uint64_t>(wallClockMillis()));

    loadSession();
    // Whether Settings offers a local Admin row at all. A hook is the only way
    // this client can make anybody an admin, so a build without one -- every
    // build that dials a real server -- draws no button.
    menus_.setAdminGrantOffered(static_cast<bool>(config_.setAdmin));
    menus_.setCreationInstallOffered(static_cast<bool>(config_.addCreation));
    // A missing settings file is a first run, not a failure: the defaults in
    // ClientSettings are already the shipped configuration.
    menus_.settings().load(settingsPath());
    menus_.setFilePaths(config.dataDir, settingsPath());
    menus_.loadSkinDraft(skinDraftPath());
    // A saved door that no staged map offers any more -- renamed, removed,
    // or a sublevel door that stopped being pickable -- is dropped here,
    // once. Kept, it would send a choice the server refuses with a notice
    // on every join, and show a picker with nothing chosen on it.
    {
        const std::string& saved = menus_.settings().spawnChoice;
        bool offered = saved.empty();
        for (const SpawnChoice& choice : spawnChoices_)
            offered |= choice.id == saved;
        if (!offered) {
            clientLog(LogLevel::Warning,
                      "[spawn] the saved spawn point \"%s\" is not on this build's maps; "
                      "starting at the default",
                      saved.c_str());
            menus_.settings().spawnChoice.clear();
        }
    }
    // No choice saved (or the one saved was dropped above): the first door
    // on the picker, since there is no Default button to light.
    if (menus_.settings().spawnChoice.empty()) {
        menus_.settings().spawnChoice = defaultSpawnChoice();
    }
    // The picker opens on the tab the saved door is filed under, so the row a
    // returning player sees is the one their choice is on.
    pickerTab_ = pickerTabOf(menus_.settings().spawnChoice);
    // Before the first frame rather than only from frame(): a --frames run
    // short enough to be one screenshot would otherwise photograph the
    // default resolution whatever the file says.
    window_.setRenderScale(cappedRenderScale(window_, menus_.settings().renderScale));
    window_.setDesynchronized(menus_.settings().desynchronizedCanvas);
#ifdef __EMSCRIPTEN__
    // Off is the page's default already (the shell's cppCanvasGpu), and
    // saying it again would undo ?canvas-gpu=1.
    gpuAccelerationApplied_ = menus_.settings().gpuAcceleration;
    if (gpuAccelerationApplied_) window_.setAccelerated(true);
#endif
    if (!net_.connect(config.host, config.port)) {
        errorOut = net_.lastError();
        return false;
    }

    // The touch controls own their own contacts, and have to say so the
    // instant a finger lands rather than on the frame that follows -- see the
    // touch section of Window's header for why the answer cannot wait.
    // Handle the touch claim.
    // Callback time O(items * bytes + buttons), space O(bytes).
    window_.setTouchClaimHandler([this](const TouchPoint& point) {
        if (!touchControlsVisible()) return false;
        if (mobile_.hits(point.x, point.y)) return true;
        const Vec2 at{point.x, point.y};
        return adminCursorEquipped() && !chatOpen_ && (menus_.open() == MenuId::None) &&
               !menus_.capturesMouse(at) && !tutorial_.capturesMouse(at);
    });

    if (config.autoMenu != MenuId::None) menus_.toggle(config.autoMenu);

    // Seeded before the first frame rather than after the join, so a
    // --frames run short enough to be one screenshot still photographs them.
    // No author: these stand in for the server's own announcements, which are
    // the lines that carry markup.
    for (const std::string& line : config.seedChat)
        net_.addLocalChat({}, line);
    for (const AppConfig::ChannelLine& line : config.seedChannelChat) {
        net_.addLocalChat(line.author, line.text, line.channel);
    }
    // A page a boot script started says so on every load, where the player
    // will read it. The script ran with the page's whole trust before the game
    // did, and one somebody talked them into keeping must not run unseen.
    const std::string bootedFrom = web::bootedThrough();
    if (!bootedFrom.empty()) {
        net_.addLocalChat("Debug", "This page was started by the boot script " + bootedFrom +
                                       ". Debug > Assets > Boot changes what runs.");
    }
    if (config.autoChatOpen) {
        chatOpen_ = true;
        chatDraft_ = config.autoChatDraft;
        chatField_.focusAtEnd(chatDraft_, 0.0);
        chatFormatOpen_ = config.autoChatFormat;
    }

    screen_ = Screen::Connecting;
    running_ = true;
    return true;
}

// Run the client event loop.
// Time O(iterations + T), space O(S) (including step() and shutdown()).
void App::run() {
    while (step()) {
    }
    shutdown();
}

// Save the current client state.
// Time O(T), space O(S) (including save() and settingsPath()).
void App::persist() {
    // Written on the way out rather than on every toggle: this is a handful of
    // switches, and a file write per click would be absurd. The flower's name
    // is remembered on the same terms.
    menus_.settings().save(settingsPath());
    menus_.saveSkinDraft();
    saveSession();
}

// Shut down the client.
// Time O(T), space O(S) (including persist()).
void App::shutdown() {
    persist();
}

// Advance the client by one frame.
// Time O(events + T), space O(S) (including the frame).
bool App::step() {
    if (!running_) return false;
#ifdef __EMSCRIPTEN__
    // Both pump and a scale change resize the backing store immediately.
    // Choose the cap from the new CSS size and DPR first, so a resize that
    // crosses a cap step never allocates a frame at the previous scale.
    window_.setRenderScale(cappedRenderScale(window_, menus_.settings().renderScale));
#endif
    if (!window_.pump()) return false;

    const double dt = window_.frameDelay(60.0);
    timeSeconds_ = window_.timeSeconds();
    frame(dt);
    // Measured around frame() and not off `dt`: dt includes the sleep that
    // frameDelay just took, so it reports the cap rather than the cost.
    const double frameMillis = (window_.timeSeconds() - timeSeconds_) * 1000.0;
    frameTimeAccum_ += frameMillis;
    ++frameTimeSamples_;
    runFrameAccum_ += frameMillis;
    ++runFrameSamples_;
    const WorldRenderer::SectionTiming& section = renderer_.sectionTiming();
    sectionMobs_.accumMillis += section.mobsMillis;
    sectionItems_.accumMillis += section.itemsMillis;
    sectionProjectiles_.accumMillis += section.projectilesMillis;
    sectionMobs_.windowPeakMillis = std::max(sectionMobs_.windowPeakMillis, section.mobsMillis);
    sectionItems_.windowPeakMillis = std::max(sectionItems_.windowPeakMillis, section.itemsMillis);
    sectionProjectiles_.windowPeakMillis =
        std::max(sectionProjectiles_.windowPeakMillis, section.projectilesMillis);
    sectionItemCount_ = section.itemCount;
    {
        // The ground, and the worst-frame record. See App::WorstFrame.
        const WorldRenderer::TerrainFrameStats ground = renderer_.takeTerrainStats();
        sectionGround_.accumMillis += ground.millis;
        sectionGround_.windowPeakMillis = std::max(sectionGround_.windowPeakMillis, ground.millis);
        groundBakedAccum_ += ground.chunksBaked;
        groundHolesWindow_ = std::max(groundHolesWindow_, ground.holes);
        groundStraightWindow_ = std::max(groundStraightWindow_, ground.straightCells);
        const std::size_t bakes = artCacheBakeCount();
        const int artBakes = static_cast<int>(bakes - artBakesSeen_);
        artBakesSeen_ = bakes;
        artBakesAccum_ += artBakes;
        const double gap = dt * 1000.0;
        frameGapWindow_ = std::max(frameGapWindow_, gap);
        const double score = std::max(gap, frameMillis);
        if (timeSeconds_ - worstFrame_.atSeconds > 10.0 ||
            score > std::max(worstFrame_.gapMillis, worstFrame_.workMillis)) {
            worstFrame_ = WorstFrame{
                gap,          frameMillis,          ground.millis,
                ground.holes, ground.straightCells, ground.chunksBaked,
                artBakes,     canvasOpsLast_,       camera_.zoom(),
                timeSeconds_, framePhases_,         static_cast<int>(net_.view().entities().size())};
        }
    }

    if (config_.screenshotAfterFrames > 0 && ++framesDrawn_ >= config_.screenshotAfterFrames) {
        if (!config_.screenshotPath.empty()) {
            window_.canvas().savePPM(config_.screenshotPath);
            std::fprintf(stderr, "wrote %s\n", config_.screenshotPath.c_str());
        }
        // The cost of the work, with the 60Hz sleep excluded -- see
        // runFrameAccum_. This is the number to compare between two builds.
        if (runFrameSamples_ > 0) {
            const double avg = runFrameAccum_ / runFrameSamples_;
            std::fprintf(stderr, "frames=%d avg=%.2fms/frame (%.1f fps uncapped)\n", runFrameSamples_,
                         avg, avg > 0 ? 1000.0 / avg : 0.0);
        }
        running_ = false;
    }

    return running_;
}

// Process incoming server messages.
// Time O(bytes + T), space O(bytes + S) (including poll() and onReconnected()).
void App::pollNetwork() {
    // Zero timeout: the frame loop sets the cadence, and blocking here would
    // couple frame rate to packet arrival.
    net_.poll(0);

    // The server is serving a build this one is not. Nothing here can talk to
    // it, and the bytes that could are on the server: on the web that is a
    // page load away, so take it. A native client has no such move and falls
    // through to the refusal message the handshake already left in lastError().
    if (net_.staleBuild) {
        net_.staleBuild = false;
        const bool reloading = web::reloadForStaleBuild();
#ifdef __EMSCRIPTEN__
        // The page was reloaded for this already and the fresh one is still
        // refused: what the server serves is newer than what it runs, which
        // is an update installed and not yet restarted onto. Wait it out.
        if (!reloading) net_.waitForServerRestart();
#else
        (void)reloading;
#endif
    }

    // The socket came back -- see onReconnected for why that is not simply
    // carrying on where the drop happened.
    if (net_.reconnected) {
        net_.reconnected = false;
        onReconnected();
    }

    // A first connection that failed and then landed on a redial. That
    // handshake is not a RE-connection -- there was never a session to put
    // back -- so onReconnected does not run, and nothing else would ever take
    // the Disconnected screen down again. Back through Connecting, which
    // resumes a stored token exactly as a first connection that worked does.
    if (screen_ == Screen::Disconnected && net_.status() == NetClient::Status::Ready) {
        screen_ = Screen::Connecting;
    }

    // The account signed in somewhere else. Before the drop test below: this
    // socket is down too, but on purpose, and it is not coming back on its own.
    if (net_.sessionReplaced) {
        net_.sessionReplaced = false;
        showSessionReplaced();
    }
    // The server sent the body home itself (a talent reset in a prestige
    // biome): the same screen a Continue leads to, minus the LeaveGame.
    if (net_.leftWorld) {
        net_.leftWorld = false;
        if (screen_ == Screen::Playing || screen_ == Screen::Dead) {
            const NetClient::TrialView trial = net_.trial();
            const bool finishedTrial = trial.known && (trial.phase == TrialPhase::Complete ||
                                                       trial.phase == TrialPhase::Failed);
            returnToTitle();
            if (finishedTrial) {
                trialPickerOpen_ = true;
                trialRefreshingPicker_ = trialIsRefreshing(trial.floor);
                selectedTrialFloor_ = std::clamp(trial.floor, 1, kTrialFloorCount);
            }
        }
    }
    // A drop does NOT take the screen away while a redial is coming. In a
    // game the world, the HUD and the panels keep drawing; on the title screen
    // the form or the lobby does; and a banner over either says what happened
    // -- a server restart is seconds of that, not a trip to a blank screen.
    // Only a failure nothing is going to repair replaces what is showing: the
    // first connection never landing, or a handshake the server refused.
    const bool titleKeepsScreen =
        (screen_ == Screen::Login || screen_ == Screen::Lobby) && net_.reconnecting();
    if (net_.status() == NetClient::Status::Failed && screen_ != Screen::Disconnected &&
        screen_ != Screen::Replaced && screen_ != Screen::Playing && screen_ != Screen::Dead &&
        !titleKeepsScreen) {
        screen_ = Screen::Disconnected;
    }
    // The account was logged out from another connection. Before the auth
    // answer below, which is what puts the server's reason on the form this
    // opens -- showLoggedOut() would blank it again if it ran second.
    if (net_.signedOutElsewhere) {
        net_.signedOutElsewhere = false;
        showLoggedOut();
    }
    if (net_.authAnswered) {
        net_.authAnswered = false;
        storedToken_.clear();
        autoAuthSentAt_ = -1;
        loginMessage_ = net_.authMessage;
        if (net_.authStatus == net::AuthStatus::Ok) {
            passwordField_.clear();
            confirmPasswordField_.clear();
            loginMessage_.clear();
            autoLogin_ = AutoLogin::Done;
            focusedField_ = -1;
            saveSession();
            // A sign-in that lands while a run is on screen: the
            // server has already taken the body out (leaveWorld) and the
            // client has dropped its world (NetClient::handleAuthResult), so
            // the screen follows them home the way a Continue would.
            if (screen_ == Screen::Playing || screen_ == Screen::Dead) {
                deathCardVisible_ = false;
                returnToTitle();
            }
            screen_ = Screen::Lobby;
        } else if (screen_ == Screen::Lobby) {
            // A reconnection's resume, refused -- the token was revoked while
            // the socket was down. onReconnected put the lobby up on the
            // strength of that token; without it this is the form's screen.
            screen_ = Screen::Login;
        }
    }
    if (net_.sessionTokenRenewed) {
        // A password change reissued this session's token. Written out now
        // rather than at shutdown: the old one is already dead server-side, so
        // a crash between here and the exit would cost a login the player has
        // no way to connect to what they just did.
        net_.sessionTokenRenewed = false;
        saveSession();
    }
    if (net_.dead() && screen_ == Screen::Playing) {
        // Open menus stay visible behind the death card.
        deathCardVisible_ = true;
        screen_ = Screen::Dead;
    }
    // A yggdrasil put the body back on its feet. Read as a one-shot flag
    // rather than as `!net_.dead()`, because --dead raises the card on a
    // client the server never told anything, and the symmetric test would
    // take it straight back down.
    if (net_.revived) {
        net_.revived = false;
        if (screen_ == Screen::Dead) {
            // The card goes with the death it was announcing; the world under
            // it never stopped drawing, so there is nothing else to restore.
            deathCardVisible_ = false;
            screen_ = Screen::Playing;
        }
    }
}

// ---------------------------------------------------------------------------
// Text entry, and what may take the keyboard
// ---------------------------------------------------------------------------

// Touch the controls visible.
// Time O(1), space O(1).
bool App::touchControlsVisible() const {
    // Playing only. There is nothing on the title screen, and nothing on the
    // death card, a thumb cannot already reach through the mirrored pointer --
    // and a stick over a dead flower steers nothing.
    if (screen_ != Screen::Playing) return false;
    // A panel standing over the controls takes the whole screen back: its own
    // buttons and its drag-and-drop are what the finger is there for, and a
    // stick underneath would swallow presses meant for it.
    if (menus_.anyOpen()) return false;
    // So does the Infinite's fullscreen map.
    if (worldMapOpen_) return false;
    // --mobile. A desktop window reports a mouse and would never show these,
    // which makes this the only way a scripted run can photograph them.
    return touchControlsWanted();
}

// Touch the controls wanted.
// Time O(1), space O(1).
bool App::touchControlsWanted() const {
    if (config_.forceTouchControls) return true;
    // A coarse pointer lets us offer touch controls before the first tap. Some tablets only
    // report touch after that tap.
    return menus_.settings().touchControlsWanted(coarsePointer_ || window_.touchSeen());
}

// Publish the keyboard regions.
// Time O(items + regions), space O(regions + items) (amortized).
void App::publishKeyboardRegions() {
    const std::vector<Rect>& boxes = ui::TextFieldRegions::instance().boxes();
    std::vector<WindowRect> regions;
    regions.reserve(boxes.size());
    for (const Rect& box : boxes) {
        regions.push_back(WindowRect{static_cast<float>(box.x), static_cast<float>(box.y),
                                     static_cast<float>(box.w), static_cast<float>(box.h)});
    }
    window_.setSoftKeyboardRegions(std::move(regions));
    // And take it away when nothing holds the caret any more. The page's own
    // handler only dismisses on a touch that lands outside every field, which
    // a line closed by Enter -- or by the panel it lived in shutting -- never
    // gets, and the keyboard would stay up over a game nobody is typing into.
    if (!keyboardCaptured()) window_.dismissSoftKeyboard();

    // The lists a finger can drag, for the same reason the fields are handed
    // over here: the window decides what a touch is as it lands.
    std::vector<WindowRect> lists;
    for (const Rect& box : ui::TouchScrollRegions::instance().boxes()) {
        lists.push_back(WindowRect{static_cast<float>(box.x), static_cast<float>(box.y),
                                   static_cast<float>(box.w), static_cast<float>(box.h)});
    }
    window_.setTouchScrollRegions(std::move(lists));
}

// Check whether a control has keyboard focus.
// Time O(1), space O(1).
bool App::keyboardCaptured() const {
    // The three things that can hold the caret, in the order updateLobby and
    // updatePlaying resolve them: a panel's field, the chat line, and the
    // lobby's name / auth fields.
    return menus_.wantsText() || chatOpen_ || nameField_.focused || focusedField_ >= 0;
}

// Edit the text.
// Time O(events * bytes), space O(bytes).
void App::editText(std::string& target, std::size_t maxLength, ui::TextFieldState& state, bool masked) {
    if (masked) state.selection.collapse(target.size());
    ui::TextEditOptions typing;
    typing.maxBytes = maxLength;
    typing.copyable = !masked;
    ui::editText(window_, target, state, timeSeconds_, typing);
    if (masked) state.selection.collapse(target.size());
}

// Update the text selection.
// Time O(bytes + T), space O(bytes + S) (amortized).
void App::updateTextSelection(Canvas& canvas) {
    ui::TextSelect& selectable = ui::TextSelect::instance();
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};

    // The menu owns the pointer while it is up, so a click on one of its rows
    // does not also start a drag through the text behind it.
    selectable.trackMouse(window_, contextMenu_.contains(mouse));
    selectable.paint(canvas);
    // The I-beam is the only sign that a label can be dragged across, and the
    // bands are tight around the glyphs, so it lands on text and nothing else.
    if (!contextMenu_.isOpen() && selectable.overText(mouse)) {
        window_.setCursorShape(CursorShape::Text);
    }

    const ui::FocusedField field = selectable.focusedField();
    const bool overField = field.valid() && field.box.w > 0 && field.box.contains(mouse);

    // Ctrl/Cmd+C over a page selection. A focused field has already had its
    // own go at the keystroke -- and now only takes it when IT has something
    // selected -- so this is what is left, and it is the only way to copy a
    // label or a chat line without going through the menu.
    if (window_.ctrlHeld() && window_.keyPressed(Key::C) && selectable.hasSelection() &&
        !(field.valid() && !field.state->selection.empty())) {
        const std::string text = selectable.selectedText();
        if (!text.empty()) window_.setClipboardText(text);
    }
    // Select All belongs to a focused field first -- editText has already
    // answered for that -- and to the page only when there is none.
    if (window_.ctrlHeld() && window_.keyPressed(Key::A) && !field.valid()) {
        selectable.selectAll();
    }

    if (window_.mousePressed(MouseButton::Right) && !contextMenu_.isOpen() &&
        !menus_.rightPressTaken()) {
        // Only over something this client owns. Over the world the right
        // button is the defend control, and a card there would eat it.
        const bool overOwnUi = overField || menus_.capturesMouse(mouse) || selectable.overText(mouse) ||
                               (chatOpen_ && (chatBox_.contains(mouse) || chatFormatCaptures(mouse)));
        const std::uint16_t petal = menus_.inventoryPetalUnderPointer();
        if (petal != kNoPetal && !overField) {
            // A petal in the inventory: the only thing to do with one here is
            // star it, which floats its type to the front of the grid.
            contextPetal_ = petal;
            const bool starred = menus_.settings().isFavoritePetal(content().petal(petal).id);
            std::vector<ui::ContextMenu::Item> items;
            items.push_back({ui::ContextAction::Favorite, starred ? "Unfavorite" : "Favorite", true});
            contextMenu_.open(mouse, std::move(items), window_.width(), window_.height());
        } else if (overOwnUi) {
            contextPetal_ = kNoPetal;
            const bool editable = field.valid();
            const bool fieldHasSelection = editable && !field.state->selection.empty();
            const bool canCopy =
                (fieldHasSelection && field.options.copyable) || selectable.hasSelection();

            std::vector<ui::ContextMenu::Item> items;
            if (editable) {
                items.push_back(
                    {ui::ContextAction::Cut, "Cut", fieldHasSelection && field.options.copyable});
            }
            items.push_back({ui::ContextAction::Copy, "Copy", canCopy});
            if (editable) {
                items.push_back({ui::ContextAction::Paste, "Paste", !window_.clipboardText().empty()});
            }
            items.push_back({ui::ContextAction::SelectAll, "Select All", true});
            contextMenu_.open(mouse, std::move(items), window_.width(), window_.height());
        }
    }

    switch (contextMenu_.update(canvas, window_)) {
        case ui::ContextAction::Copy: {
            const std::string text =
                field.valid() && !field.state->selection.empty() && field.options.copyable
                    ? field.state->selection.of(*field.value)
                    : selectable.selectedText();
            if (!text.empty()) window_.setClipboardText(text);
            break;
        }
        case ui::ContextAction::Cut: {
            if (!field.valid() || !field.options.copyable) break;
            const std::string text = field.state->selection.of(*field.value);
            if (text.empty()) break;
            window_.setClipboardText(text);
            const std::size_t at = field.state->selection.begin();
            field.value->erase(at, field.state->selection.end() - at);
            field.state->selection.collapse(at);
            field.state->caretSeconds = timeSeconds_;
            break;
        }
        case ui::ContextAction::Paste: {
            // On the web, the last paste event is the only clipboard text available to the
            // page.
            if (!field.valid()) break;
            ui::TextEditFrame paste;
            paste.pasted = window_.clipboardText();
            if (paste.pasted.empty()) break;
            ui::editText(paste, *field.value, field.state->selection, field.options);
            field.state->caretSeconds = timeSeconds_;
            break;
        }
        case ui::ContextAction::SelectAll:
            if (field.valid())
                field.state->selection.selectAll(*field.value);
            else
                selectable.selectAll();
            break;
        case ui::ContextAction::Favorite:
            if (contextPetal_ != kNoPetal && contextPetal_ < content().petalCount()) {
                menus_.settings().toggleFavoritePetal(content().petal(contextPetal_).id);
                // Saved now rather than on the way out: a star is a deliberate
                // choice, and losing it to a crash would read as it not taking.
                menus_.settings().save(settingsPath());
            }
            contextPetal_ = kNoPetal;
            break;
        case ui::ContextAction::None:
            break;
    }
}

// ---------------------------------------------------------------------------
// Coming back, and leaving
// ---------------------------------------------------------------------------

// Restore the client state after reconnecting.
// Time O(bytes + T), space O(bytes + S).
void App::onReconnected() {
    // Only the server knows whether the previous flower is still alive.
    deathCardVisible_ = false;
    loginMessage_.clear();

    // The account outlives the socket, so it is presented again rather than
    // asked for -- and the lobby goes up on the strength of it, rather than
    // the login form flashing for the round trip the resume takes. A token the
    // new server refuses moves the screen on to the form (see pollNetwork).
    const std::string token = net_.sessionToken().empty() ? storedToken_ : net_.sessionToken();
    screen_ = token.empty() ? Screen::Login : Screen::Lobby;
    if (!token.empty()) {
        net_.resumeSession(token);
        net_.addSystemMessage("Reconnected to the server.");
    } else {
        net_.addSystemMessage("Reconnected to the server. Please log in again.");
    }
}

// Return to the title screen.
// Time O(n), space O(bytes).
void App::leaveToTitle() {
    const bool inTrial = isTrialRealm(net_.view().realm());
    net_.leaveGame();
    if (!inTrial) returnToTitle();
}

// Return to the title screen.
// Time O(1), space O(1).
void App::returnToTitle() {
    menus_.close();
    // Leaving before the last card lets the player try again on the next join.
    tutorial_.endGame();
    beginSceneWipe(false);
    screen_ = Screen::Lobby;
}

// Sign out of the current account.
// Time O(n), space O(bytes).
void App::logout() {
    // Not leaveToTitle(): that lands on the lobby, which is the one screen a
    // logged-out client must not be on. The body itself is NetClient's to take
    // off the server -- it leaves the game before it sends the logout, because
    // the account a flower would be saved into goes away with the session.
    net_.logout();
    showLoggedOut();
}

// Show the logged out.
// Time O(1), space O(1).
void App::showLoggedOut() {
    const bool inWorld = screen_ == Screen::Playing || screen_ == Screen::Dead;
    if (inWorld) tutorial_.endGame();
    menus_.close();

    // Clear the stored token explicitly because saveSession() skips empty sessions.
    storedToken_.clear();
    // A temporary, so the stream is closed again before saveSession() opens
    // the same path.
    std::ofstream(config_.sessionFile, std::ios::trunc);
    saveSession();

    // The form opens the way it does on a first run: blank, unfocused, and
    // with no message left over from the session that just ended.
    usernameField_.clear();
    passwordField_.clear();
    confirmPasswordField_.clear();
    loginMessage_.clear();
    focusedField_ = -1;
    registering_ = false;
    advancedOpen_ = false;
    pressedControl_.clear();
    pendingAuth_.clear();
    // Out of Registering, so a late UsernameTaken answer cannot send the
    // scripted login after a deliberate logout: Registering is the only state
    // anything tests (updateLogin).
    autoLogin_ = AutoLogin::Done;

    deathCardVisible_ = false;
    chatOpen_ = false;
    chatDraft_.clear();
    chatSuggestion_ = -1;
    chatField_.blur();
    nameField_.blur();

    // Only worth a wipe when there is a world to hide: lobby and login are the
    // same scene with a different card on it, and wiping between them would
    // read as a stutter rather than a transition.
    if (inWorld) beginSceneWipe(false);
    screen_ = Screen::Login;
}

// Show the session replaced.
// Time O(1), space O(1).
void App::showSessionReplaced() {
    const bool inWorld = screen_ == Screen::Playing || screen_ == Screen::Dead;
    if (inWorld) tutorial_.endGame();
    menus_.close();

    // Whatever was half-done on the old screen is over: nothing typed here is
    // going anywhere, and the form a resume might land on opens blank.
    deathCardVisible_ = false;
    chatOpen_ = false;
    chatDraft_.clear();
    chatSuggestion_ = -1;
    chatField_.blur();
    nameField_.blur();
    focusedField_ = -1;
    pressedControl_.clear();
    pendingAuth_.clear();
    loginMessage_.clear();

    if (inWorld) beginSceneWipe(false);
    screen_ = Screen::Replaced;
}

// ---------------------------------------------------------------------------
// Scene wipe
// ---------------------------------------------------------------------------

#ifdef __EMSCRIPTEN__
// Release the cached canvases.
// Time O(1), space O(1).
void App::dropCanvasCaches() {
    ui::resetTextAtlas();
    resetArtCache();
    sprites_.forgetMeasurements();
    renderer_.dropCanvasCaches();
    menus_.dropCanvasCaches();
    chatTranscript_.reset();
    darkMap_.dropCanvasCaches();
    vignetteBitmap_.reset();
    minimapStatic_.reset();
    minimapStaticGlow_.reset();
    endlessMinimap_.clear();
    mazeMinimapStatic_.reset();
    // A wipe or an iris under way carries on, over black: they both take a
    // missing still as that.
    wipe_.snapshot.reset();
    teleportIris_.snapshot.reset();
}
#endif

// Get the snapshot window.
// Time O(1), space O(1).
std::unique_ptr<Canvas> App::snapshotWindow() {
    Canvas& canvas = window_.canvas();
    // Copy the full backing store in pixels. Design units would crop the image on high-density
    // displays.
    const int width = canvas.pixelWidth();
    const int height = canvas.pixelHeight();
    if (width <= 0 || height <= 0) return nullptr;
    auto snapshot = std::make_unique<Canvas>(Canvas::createVirtual(width, height));
    snapshot->drawCanvas(canvas, 0, 0, static_cast<float>(width), static_cast<float>(height));
    return snapshot;
}

namespace {

/// gardn's MAX_TRANSITION_CIRCLE (Client/Game.cc). gardn counts it in canvas
/// pixels at Ui::scale 1, which is our design unit. Raised to the half
/// diagonal on a window wide enough that 2500 would leave the corners.
/// Calculate the iris maximum radius.
/// Time O(1), space O(1).
double irisMaxRadius(double width, double height) {
    return std::max(2500.0, 0.5 * std::sqrt(width * width + height * height));
}

/// One frame of gardn's transition_circle (Game::tick): growing multiplies by
/// 1.05 per 60 Hz frame and adds dt/5; shrinking divides and subtracts. dt is
/// in milliseconds, as gardn's Ui::dt is.
/// Get the gardn iris step.
/// Time O(1), space O(1).
double gardnIrisStep(double radius, double dtMs, bool grow, double maxRadius) {
    const double factor = std::pow(1.05, dtMs * 60.0 / 1000.0);
    const double next = grow ? radius * factor + dtMs / 5.0 : radius / factor - dtMs / 5.0;
    return std::clamp(next, 0.0, maxRadius);
}

/// gardn strokes the circle 0xff222222, Ui::scale * 10 wide.
constexpr std::uint32_t kIrisRim = 0x222222u;
constexpr float kIrisRimWidth = 10.0f;

} // namespace

// Start the scene wipe.
// Time O(1), space O(1).
void App::beginSceneWipe(bool toGame) {
    // Going out, snapshot BEFORE the scene commits. Nothing has painted yet
    // this frame, so the window still holds the last frame of the world, which
    // is what shrinks over the live title screen. Going in needs no still:
    // the title outside the hole is painted live, as gardn's is.
    if (toGame)
        wipe_.snapshot.reset();
    else
        wipe_.snapshot = snapshotWindow();
    wipe_.holeGrows = toGame;
    wipe_.phase = SceneWipe::Phase::Covered;
    wipe_.phaseStartSeconds = timeSeconds_;
    wipe_.lastSeconds = timeSeconds_;
    // Going in, the hole starts shut; going out, the still starts as the whole
    // screen and shrinks, as gardn's circle does when the game is left.
    wipe_.radius = toGame ? 0.0 : irisMaxRadius(window_.canvas().width(), window_.canvas().height());
}

// Check whether the next scene is ready.
// Time O(1), space O(1).
bool App::wipeReadyToReveal() const {
    // Going back to the title there is nothing to wait for. Going into a game
    // the hold lasts until the player's own body has actually arrived, so the
    // reveal never opens on an empty world.
    if (!wipe_.holeGrows) return true;
    return (screen_ == Screen::Playing || screen_ == Screen::Dead) && net_.view().self().netId != 0;
}

// Render the scene wipe.
// Time O(T), space O(S) (including drawTitleBackground() and drawLoading()).
void App::drawSceneWipe(Canvas& canvas) {
    if (wipe_.phase == SceneWipe::Phase::Idle) return;
    // A scripted capture wants the finished scene, not the second or so of
    // transition on the way into it. Skipped rather than shortened, so a run
    // that lands mid-wipe still photographs the screen the flags asked for.
    if (config_.screenshotAfterFrames > 0) {
        wipe_.phase = SceneWipe::Phase::Idle;
        wipe_.snapshot.reset();
        return;
    }

    /// A stall must not leave the screen covered forever, so the hold gives up.
    constexpr double kCoveredTimeoutSeconds = 8.0;

    const double dtMs = std::max(0.0, (timeSeconds_ - wipe_.lastSeconds) * 1000.0);
    wipe_.lastSeconds = timeSeconds_;

    const double width = canvas.width();
    const double height = canvas.height();
    const double maxRadius = irisMaxRadius(width, height);
    if (wipe_.phase == SceneWipe::Phase::Covered) {
        if (wipeReadyToReveal() || timeSeconds_ - wipe_.phaseStartSeconds > kCoveredTimeoutSeconds)
            wipe_.phase = SceneWipe::Phase::Wiping;
    } else {
        wipe_.radius = gardnIrisStep(wipe_.radius, dtMs, wipe_.holeGrows, maxRadius);
    }
    const double radius = wipe_.radius;
    const double centreX = width * 0.5;
    const double centreY = height * 0.5;

    canvas.save();
    canvas.beginPath();
    if (wipe_.holeGrows) {
        // Everything OUTSIDE the growing hole keeps the outgoing still. The
        // counter-clockwise arc punches the hole out of the rectangle by
        // winding against it.
        //
        // The angles run kTau -> 0, not 0 -> kTau. A reversed arc's sweep is
        // normalised with fmod unless it is already a whole turn NEGATIVE, so
        // asking for (0, +kTau) counter-clockwise degenerates to a zero-length
        // arc and the hole never appears.
        canvas.rect(0, 0, static_cast<float>(width), static_cast<float>(height));
        canvas.arc(static_cast<float>(centreX), static_cast<float>(centreY), static_cast<float>(radius),
                   static_cast<float>(kTau), 0.0f, true);
    } else {
        canvas.arc(static_cast<float>(centreX), static_cast<float>(centreY), static_cast<float>(radius),
                   0, static_cast<float>(kTau));
    }
    canvas.clip();
    if (wipe_.holeGrows) {
        // The live title screen outside the hole, as gardn keeps rendering
        // its title UI until transition_circle reaches its cap: the moving
        // backdrop and the Loading... line the join was showing.
        drawTitleBackground(canvas, timeSeconds_);
        drawLoading(canvas, timeSeconds_);
    } else if (wipe_.snapshot) {
        canvas.drawCanvas(*wipe_.snapshot, 0, 0, static_cast<float>(width), static_cast<float>(height));
    } else {
        // No still to hold up, so the wipe falls through black instead.
        setFill(canvas, kInk);
        canvas.fillRect(0, 0, static_cast<float>(width), static_cast<float>(height));
    }
    canvas.restore();

    if (radius > 0) {
        canvas.save();
        setStroke(canvas, kIrisRim);
        canvas.setLineWidth(kIrisRimWidth);
        canvas.strokeCircle(static_cast<float>(centreX), static_cast<float>(centreY),
                            static_cast<float>(radius));
        canvas.restore();
    }

    const bool done = wipe_.holeGrows ? radius >= maxRadius : radius <= 0;
    if (wipe_.phase == SceneWipe::Phase::Wiping && done) {
        wipe_.phase = SceneWipe::Phase::Idle;
        wipe_.snapshot.reset();
    }
}

// Render the boot fade.
// Time O(1), space O(1).
void App::drawBootFade(Canvas& canvas) {
    constexpr double kBootFadeSeconds = 1.0;
    /// How steep the curve is: the cover is exp(-k t), rescaled so it lands on
    /// exactly zero at kBootFadeSeconds instead of trailing off forever.
    constexpr double kBootFadeSteepness = 5.0;
    if (bootFadeStartSeconds_ < 0) bootFadeStartSeconds_ = timeSeconds_;
    // A scripted capture wants the screen, not a fade, as with the wipe.
    if (config_.screenshotAfterFrames > 0) return;
    const double t = (timeSeconds_ - bootFadeStartSeconds_) / kBootFadeSeconds;
    if (t >= 1.0) return;
    const double floor = std::exp(-kBootFadeSteepness);
    const double cover = std::clamp(
        (std::exp(-kBootFadeSteepness * std::max(t, 0.0)) - floor) / (1.0 - floor), 0.0, 1.0);
    if (cover <= 0) return;
    // From the loading page's own grey (client/web/shell.html), so the page
    // gives way to the game without a flash of another colour.
    constexpr std::uint32_t kLoadingGrey = 0x171717u;
    canvas.save();
    setFill(canvas, kLoadingGrey, cover);
    canvas.fillRect(0, 0, static_cast<float>(canvas.width()), static_cast<float>(canvas.height()));
    canvas.restore();
}

// Start the teleport iris.
// Time O(1), space O(1).
void App::followCamera(Vec2 target) {
    const double zoom = camera_.zoom() > 1e-6 ? camera_.zoom() : 1.0;
    const Vec2 drawn{camera_.viewportWidth() / zoom, camera_.viewportHeight() / zoom};
    camera_.snapTo(net_.terrain().cameraCentre(target, drawn, net_.view().realm()));
}

void App::beginTeleportIris() {
    // Before anything has painted this frame: the window still holds the last
    // frame from before the jump, which is what the iris closes over.
    teleportIris_.snapshot = snapshotWindow();
    teleportIris_.phase = TeleportIris::Phase::Closing;
    teleportIris_.lastSeconds = timeSeconds_;
    teleportIris_.radius = irisMaxRadius(window_.canvas().width(), window_.canvas().height());
}

// Render the teleport iris.
// Time O(1), space O(1).
void App::drawTeleportIris(Canvas& canvas) {
    if (teleportIris_.phase == TeleportIris::Phase::Idle) return;
    // An iris still running when the world goes away would close over the
    // title screen, and a scripted capture wants the world rather than the
    // transition, as the scene wipe's does.
    const bool inWorld = screen_ == Screen::Playing || screen_ == Screen::Dead;
    if (!inWorld || config_.screenshotAfterFrames > 0) {
        teleportIris_.phase = TeleportIris::Phase::Idle;
        teleportIris_.snapshot.reset();
        return;
    }

    const double dtMs = std::max(0.0, (timeSeconds_ - teleportIris_.lastSeconds) * 1000.0);
    teleportIris_.lastSeconds = timeSeconds_;
    const bool closing = teleportIris_.phase == TeleportIris::Phase::Closing;

    const float width = static_cast<float>(canvas.width());
    const float height = static_cast<float>(canvas.height());
    const double centreX = width * 0.5;
    const double centreY = height * 0.5;
    const double maxRadius = irisMaxRadius(width, height);
    // gardn's circle: shrinking while the jump is under way, growing once the
    // far end is there.
    teleportIris_.radius = gardnIrisStep(teleportIris_.radius, dtMs, !closing, maxRadius);
    const double radius = teleportIris_.radius;

    canvas.save();
    canvas.beginPath();
    if (closing && teleportIris_.snapshot) {
        // Black everywhere, and the frame from before the jump inside the
        // shrinking circle. Whatever the world has done since is behind both.
        setFill(canvas, kInk);
        canvas.fillRect(0, 0, width, height);
        canvas.arc(static_cast<float>(centreX), static_cast<float>(centreY), static_cast<float>(radius),
                   0, static_cast<float>(kTau));
        canvas.clip();
        canvas.drawCanvas(*teleportIris_.snapshot, 0, 0, width, height);
    } else {
        // Black outside the circle and the live world inside it. The arc winds
        // against the rectangle to punch the hole, and runs kTau -> 0 for the
        // reason drawSceneWipe gives.
        canvas.rect(0, 0, width, height);
        canvas.arc(static_cast<float>(centreX), static_cast<float>(centreY), static_cast<float>(radius),
                   static_cast<float>(kTau), 0.0f, true);
        canvas.clip();
        setFill(canvas, kInk);
        canvas.fillRect(0, 0, width, height);
    }
    canvas.restore();

    if (radius > 0) {
        canvas.save();
        setStroke(canvas, kIrisRim);
        canvas.setLineWidth(kIrisRimWidth);
        canvas.strokeCircle(static_cast<float>(centreX), static_cast<float>(centreY),
                            static_cast<float>(radius));
        canvas.restore();
    }

    if (closing && radius <= 0) {
        // Shut: the next frame starts opening on the far end of the jump.
        teleportIris_.phase = TeleportIris::Phase::Opening;
        teleportIris_.snapshot.reset();
    } else if (!closing && radius >= maxRadius) {
        teleportIris_.phase = TeleportIris::Phase::Idle;
    }
}

// ---------------------------------------------------------------------------
// Session persistence
// ---------------------------------------------------------------------------

// Load the session.
// Time O(bytes), space O(bytes).
void App::loadSession() {
    std::ifstream in(config_.sessionFile);
    if (!in) return;
    // Two lines: the session token, then the flower's name. Only a token is
    // ever stored -- never the password -- so a stolen or shared machine leaks
    // at most one revocable, expiring handle. A file written by an older build
    // has only the first line, which reads back as an empty name.
    std::getline(in, storedToken_);
    std::getline(in, playerName_);
}

// Save the session.
// Time O(1), space O(1).
void App::saveSession() const {
    // A page hide during the initial resume must not overwrite the saved
    // token with an empty first line just because the flower has a name.
    if (!storedToken_.empty()) return;
    if (net_.sessionToken().empty() && playerName_.empty()) return;
    std::ofstream out(config_.sessionFile, std::ios::trunc);
    if (out) out << net_.sessionToken() << "\n" << playerName_ << "\n";
}

// Get the settings path.
// Time O(bytes), space O(bytes).
std::string App::settingsPath() const {
    // Beside the session file, so one config directory holds both and a
    // portable install stays portable.
    return config_.sessionFile + "-settings";
}

// Get the skin draft path.
// Time O(bytes), space O(bytes).
std::string App::skinDraftPath() const {
    return config_.sessionFile + "-skin-draft";
}

// ---------------------------------------------------------------------------
// The stats readout
// ---------------------------------------------------------------------------

namespace {

/// The wasm heap's size for the worst-frame line: a heap that grew during a
/// hitch is a copy of all of it, and this is how to see that it did.
/// Format the heap text.
/// Time O(1), space O(1).
std::string heapText() {
#ifdef __EMSCRIPTEN__
    const double mb = static_cast<double>(emscripten_get_heap_size()) / (1024.0 * 1024.0);
    return ", heap " + std::to_string(static_cast<int>(mb)) + "MB";
#else
    return "";
#endif
}

} // namespace

// Check whether the stats are visible.
// Time O(1), space O(1).
bool App::statsVisible() const {
    return config_.showStats || menus_.settings().showStats;
}

// Render the stats counters.
// Time O(n^2 + T), space O(bytes + S) (amortized).
void App::drawStatsCounters(Canvas& canvas, bool titleScreen) {
    TextStyle style;
    style.size = 11.0;
    style.align = Align::Right;
    style.baseline = Baseline::Bottom;

    struct Line {
        std::string text;
        std::uint32_t fill;
    };
    std::vector<Line> lines;

    if (titleScreen) {
        // The lobby has no world statistics yet.
        lines = {
            {"FPS: " + std::to_string(framesPerSecond_) + " | Memory: 0.00 MB", 0x00FF00u},
        };
    } else {
        int players = 0;
        int mobs = 0;
        for (const auto& entry : net_.view().entities()) {
            if (entry.second.kind == net::EntityKind::Player)
                ++players;
            else if (entry.second.kind == net::EntityKind::Mob)
                ++mobs;
        }

        // The list is drawn from the bottom up.

        // Wait for the first position update before reporting coordinates.
        if (net_.view().self().netId != 0) {
            const Vec2 me = net_.view().selfDrawnPosition();
            lines.push_back({"Pos: " + std::to_string(static_cast<long>(std::lround(me.x))) + ", " +
                                 std::to_string(static_cast<long>(std::lround(me.y))),
                             0xFFD700u});
        }

        // A missing ping and a round trip of zero milliseconds mean different things.
        const double ping = net_.averagePingMillis();
        const std::string pingText =
            ping > 0 ? std::to_string(static_cast<int>(std::lround(ping))) + "ms" : "--";
        lines.push_back({"Ping: " + pingText + " (" + net_.connectionQuality() + ")" +
                             " | In: " + formatBytes(incomingBytesPerSecond_) + "/s" +
                             " | Out: " + formatBytes(outgoingBytesPerSecond_) + "/s",
                         0xA78BFAu});

        if (!topWireEvents_.empty()) {
            std::string top = "Top: ";
            for (std::size_t i = 0; i < topWireEvents_.size(); ++i) {
                const NetClient::WireEvent& event = topWireEvents_[i];
                if (i > 0) top += " | ";
                // The bundled font lacks arrow glyphs. Use angle brackets to show traffic
                // direction.
                top += event.incoming ? "< " : "> ";
                top += event.name;
                top += " " + formatBytes(event.bytes) + "/s";
            }
            lines.push_back({top, 0xA78BFAu});
        }

        lines.push_back({"Players: " + std::to_string(players), 0x4ECDC4u});
        lines.push_back({"Mobs: " + std::to_string(mobs), 0xFF6B6Bu});

        // The work cost of a frame, which is the number that says whether the
        // frame rate is a budget problem or just the 60Hz cap.
        const std::string frameText = frameTimeAvgMs_ > 0 ? twoDecimals(frameTimeAvgMs_) + "ms" : "--";
        // Memory here refers only to cached offscreen canvases.
        lines.push_back({"FPS: " + std::to_string(framesPerSecond_) + " (" + frameText +
                             "/frame) | Memory: 0.00 MB",
                         0x00FF00u});

        // Get the section.
        // Callback time O(bytes), space O(bytes).
        const auto section = [](const SectionStats& stats) {
            return twoDecimals(stats.avgMillis) + "/" + oneDecimal(stats.peakMillis) + "ms";
        };
        lines.push_back({"Render avg/peak: items " + section(sectionItems_) + " (" +
                             std::to_string(sectionItemCount_) + ") | mobs " + section(sectionMobs_) +
                             " | proj " + section(sectionProjectiles_),
                         0xFACC15u});
        // The ground: where a zoom hitch lives. `holes` are chunks on screen
        // not baked yet, painted straight (`cells`) until they are; `art` is
        // pictures rasterised from SVG. A healthy frame has none of either.
        lines.push_back({"Ground avg/peak: " + section(sectionGround_) + " | chunks baked " +
                             std::to_string(groundBakedPerSecond_) + "/s | holes " +
                             std::to_string(groundHolesPeak_) + " (" +
                             std::to_string(groundStraightPeak_) + " cells) | art " +
                             std::to_string(artBakesPerSecond_) + "/s | gap peak " +
                             oneDecimal(frameGapPeak_) + "ms",
                         0x34D399u});
        if (worstFrame_.atSeconds > timeSeconds_ - 10.0) {
            const WorstFrame& w = worstFrame_;
            lines.push_back({"Worst frame (10s): gap " + oneDecimal(w.gapMillis) + "ms, work " +
                                 oneDecimal(w.workMillis) + "ms, ground " + oneDecimal(w.groundMillis) +
                                 "ms, holes " + std::to_string(w.holes) + ", cells " +
                                 std::to_string(w.straightCells) + ", baked " +
                                 std::to_string(w.chunksBaked) + ", art " + std::to_string(w.artBakes) +
                                 ", ops " + std::to_string(w.canvasOps) + ", zoom " +
                                 twoDecimals(w.zoom) + heapText(),
                             0xF472B6u});
            // Where that frame's own time went: the network (snapshots
            // applied), the update, the world draw (ground included), the
            // HUD, the menus, and handing the frame to the browser.
            lines.push_back({"  phases: net " + oneDecimal(w.phases.net) + " | update " +
                                 oneDecimal(w.phases.update) + " | world " +
                                 oneDecimal(w.phases.world) + " | hud " + oneDecimal(w.phases.hud) +
                                 " | menus " + oneDecimal(w.phases.menus) + " | present " +
                                 oneDecimal(w.phases.present) + " ms | entities " +
                                 std::to_string(w.entities),
                             0xF472B6u});
        }

#ifdef __EMSCRIPTEN__
        // The half of the frame the layer timings above cannot see. `ops` is
        // how many drawing calls the frame produced and `browser` is what the
        // page charged to consume them; frame time minus that is the client's
        // own arithmetic. A frame that is slow with a low op count and a small
        // browser figure is slow in neither -- look at the network or the
        // simulation instead.
        // One line, as a pointer to the rest: the full breakdown is the debug
        // panel's Profiling tab, which has room to sort and to name things.
        // The counters overlay is meant to be readable while playing.
        lines.push_back({"Canvas: " + std::to_string(canvasOpsPerFrame_) + " ops | browser " +
                             section(sectionCanvas_) + "  (J -> Profiling for the breakdown)",
                         0x60A5FAu});
#endif
    }

    double y = canvas.height() - 8.0;
    for (const Line& line : lines) {
        style.fill = line.fill;
        text(canvas, line.text, canvas.width() - 8.0, y, style);
        y -= 15.0;
    }
}

} // namespace flix
