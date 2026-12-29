// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/afk_view.h"
#include "client/app.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "client/app_internal.h"
#include "client/ease.h"
#include "client/interpolation.h"
#include "client/render/art_cache.h"
#include "client/ui/draw.h"
#include "client/ui/item_tile.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "client/ui/touch_scroll.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include "client/ui/text_atlas.h"
#endif

namespace flix {
using namespace flix::ui;

namespace {
constexpr std::uint32_t kDeathWashColor = 0x464646u;
constexpr double kDeathWashAlpha = 0.54;

const double kDeathCardEaseSeconds = easeTimeConstant(0.2);
const double kLowHealthVignetteEaseSeconds = easeTimeConstant(0.1);
constexpr double kLoadoutZoomEaseSeconds = 0.15;

constexpr double kKeyboardLiftMargin = 16.0;
const double kKeyboardLiftEaseSeconds = easeTimeConstant(0.3);
} // namespace

// Mark the phase operations.
// Time O(1), space O(1).
void App::markPhaseOps(OpPhase phase) {
#ifdef __EMSCRIPTEN__
    const int now = canvasOpsEmitted();
    canvasPhaseAccum_[static_cast<std::size_t>(phase)] += now - canvasPhaseMark_;
    canvasPhaseMark_ = now;
#else
    (void)phase;
#endif
}

// Update the simulation view before drawing. Draw order also sets which panel
// receives a click when two panels overlap.
// Process input, update the game and render a frame.
// Time O(events + T), space O(S) (including updates and drawing).
void App::frame(double dt) {
    const double easeStep = framePeriod().advance(dt);
    framePhases_ = {};
    auto last = std::chrono::steady_clock::now();
    // Take the phase.
    // Callback time O(1), space O(1).
    const auto takePhase = [&](double& elapsed) {
        const auto now = std::chrono::steady_clock::now();
        elapsed = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
    };

    pollNetwork();
    refreshDesigns();
    takePhase(framePhases_.net);
    net_.trimEndlessTerrain(net_.view().selfDrawnPosition(), 2);

    beginInputFrame();
    updateFrameStats();
    Canvas& canvas = prepareCanvas();
    updateTouchControls(dt);
    updateWorldView(easeStep);
    updateScreen(dt);

    // A screen update can finish a join or return us to the lobby.
    const bool inWorld = showingWorld();
#ifdef __EMSCRIPTEN__
    // The world renderer already restricts terrain and entities to the view.
    // A second, per-pixel occlusion pass over the whole backing store costs
    // more than the few covered draws it saves during gameplay.
    canvas.setCulling(!inWorld);
#endif
    const double zoomTarget = updateRenderOptions(inWorld);
    handleMenuRequests(inWorld);
    net_.flush();

    beginDraw();
    if (inWorld) {
        const Vec2 player = prepareWorld(dt, zoomTarget);
        takePhase(framePhases_.update);
        renderer_.draw(canvas, net_.view(), camera_, player, timeSeconds_);
        takePhase(framePhases_.world);
        setArtCacheZoomEasing(false);
        drawWorldOverlays(canvas);
        markPhaseOps(OpPhase::World);
        if (hudHidden_)
            trialStartButton_ = {};
        else
            drawHud(canvas, timeSeconds_);
        markPhaseOps(OpPhase::Hud);
        takePhase(framePhases_.hud);
        drawGamePanels(canvas, dt);
    } else {
        drawTitlePanels(canvas, dt);
    }
    markPhaseOps(OpPhase::Panels);
    updateTextSelection(canvas);
    drawTeleportIris(canvas);
    drawSceneWipe(canvas);
    drawBootFade(canvas);
    publishKeyboardRegions();
    // Panel clicks can queue requests during drawing, after the input
    // flush. Get them on the wire before present and the next frame.
    net_.flush();
    takePhase(framePhases_.menus);
    window_.present();
#ifdef __EMSCRIPTEN__
    if (!firstFrameShown_) {
        firstFrameShown_ = true;
        EM_ASM({ if (Module.flixFirstFrame) Module.flixFirstFrame(); });
    }
#endif
    takePhase(framePhases_.present);

    // The browser can't receive a reply during a frame. Ping after the draw
    // so the network measurement doesn't include the time spent rendering.
    pingIfDue();
    collectCanvasStats();
}

// Check whether the game world is visible.
// Time O(1), space O(1).
bool App::showingWorld() const {
    return screen_ == Screen::Playing || screen_ == Screen::Dead;
}

// Refresh the designs.
// Time O(items + T), space O(S) (including refreshPetal() and refreshMob()).
void App::refreshDesigns() {
    for (const NetClient::ChangedDesign& design : net_.takeChangedCreationDesigns()) {
        if (design.petal)
            sprites_.refreshPetal(content(), design.index);
        else
            sprites_.refreshMob(content(), design.index);
    }
}

// Start collecting input for the frame.
// Time O(bands + items * bytes), space O(bands + bytes).
void App::beginInputFrame() {
    // Fields and scroll regions register during both update and draw.
    ui::TextSelect::instance().beginFrame();
    ui::TextFieldRegions::instance().beginFrame();
    ui::TouchScrollRegions::instance().beginFrame();
    window_.setCursorShape(CursorShape::Arrow);
}

// Update the frame stats.
// Time O(bytes + items log items), space O(items).
void App::updateFrameStats() {
    // Sample all counters over the same one-second window.
    ++frameCounter_;
    if (timeSeconds_ - fpsWindowStart_ >= 1.0) {
        framesPerSecond_ = frameCounter_;
        frameCounter_ = 0;
        fpsWindowStart_ = timeSeconds_;
        frameTimeAvgMs_ = frameTimeSamples_ > 0 ? frameTimeAccum_ / frameTimeSamples_ : 0.0;
        for (std::size_t i = 0; i < canvasPhaseOps_.size(); ++i) {
            canvasPhaseOps_[i] = frameTimeSamples_ > 0 ? canvasPhaseAccum_[i] / frameTimeSamples_ : 0;
            canvasPhaseAccum_[i] = 0;
        }
        for (std::size_t i = 0; i < canvasTypeAccum_.size(); ++i) {
            profiling_.byType[i] = frameTimeSamples_ > 0 ? canvasTypeAccum_[i] / frameTimeSamples_ : 0;
            canvasTypeAccum_[i] = 0;
        }
        menuStripOps_ = frameTimeSamples_ > 0 ? menuStripAccum_ / frameTimeSamples_ : 0;
        menuBarOps_ = frameTimeSamples_ > 0 ? menuBarAccum_ / frameTimeSamples_ : 0;
        menuPanelOps_ = frameTimeSamples_ > 0 ? menuPanelAccum_ / frameTimeSamples_ : 0;
        menuStripAccum_ = menuBarAccum_ = menuPanelAccum_ = 0;
        canvasOpsPerFrame_ = frameTimeSamples_ > 0 ? canvasOpAccum_ / frameTimeSamples_ : 0;
        canvasBatchesPerFrame_ = frameTimeSamples_ > 0 ? canvasBatchAccum_ / frameTimeSamples_ : 0;
        canvasOpAccum_ = 0;
        canvasBatchAccum_ = 0;
        groundBakedPerSecond_ = groundBakedAccum_;
        groundBakedAccum_ = 0;
        groundHolesPeak_ = groundHolesWindow_;
        groundHolesWindow_ = 0;
        groundStraightPeak_ = groundStraightWindow_;
        groundStraightWindow_ = 0;
        artBakesPerSecond_ = artBakesAccum_;
        artBakesAccum_ = 0;
        frameGapPeak_ = frameGapWindow_;
        frameGapWindow_ = 0;
        for (SectionStats* section :
             {&sectionMobs_, &sectionItems_, &sectionProjectiles_, &sectionCanvas_, &sectionGround_}) {
            section->avgMillis = frameTimeSamples_ > 0 ? section->accumMillis / frameTimeSamples_ : 0.0;
            section->peakMillis = section->windowPeakMillis;
            section->accumMillis = 0;
            section->windowPeakMillis = 0;
        }
        frameTimeAccum_ = 0;
        frameTimeSamples_ = 0;
        net_.takeWireStats(incomingBytesPerSecond_, outgoingBytesPerSecond_, topWireEvents_);
    }

#ifdef __EMSCRIPTEN__
    profiling_.available = true;
    profiling_.opsPerFrame = canvasOpsPerFrame_;
    profiling_.batches = canvasBatchesPerFrame_;
    profiling_.browserAvgMillis = sectionCanvas_.avgMillis;
    profiling_.browserPeakMillis = sectionCanvas_.peakMillis;
    profiling_.frameMillis = frameTimeAvgMs_;
    profiling_.world = canvasPhaseOps_[static_cast<std::size_t>(OpPhase::World)];
    profiling_.hud = canvasPhaseOps_[static_cast<std::size_t>(OpPhase::Hud)];
    profiling_.panels = canvasPhaseOps_[static_cast<std::size_t>(OpPhase::Panels)];
    profiling_.other = canvasPhaseOps_[static_cast<std::size_t>(OpPhase::Other)];
    profiling_.menuBar = menuBarOps_;
    profiling_.menuStrip = menuStripOps_;
    profiling_.menuPanel = menuPanelOps_;
    artCacheStats(profiling_.bakedEntries, profiling_.bakedBytes);
    {
        const ui::TextAtlasStats atlas = ui::textAtlasStats();
        profiling_.textRuns = atlas.runs;
        profiling_.textBaked = atlas.bakedLastFrame;
    }
    menus_.setProfiling(&profiling_);
#endif
}

// Set up the canvas for the frame.
// Time O(1), space O(1).
Canvas& App::prepareCanvas() {
#ifndef __EMSCRIPTEN__
    window_.setRenderScale(cappedRenderScale(window_, menus_.settings().renderScale));
#endif
    window_.setDesynchronized(menus_.settings().desynchronizedCanvas);
#ifdef __EMSCRIPTEN__
    if (menus_.settings().gpuAcceleration != gpuAccelerationApplied_) {
        gpuAccelerationApplied_ = menus_.settings().gpuAcceleration;
        window_.setAccelerated(gpuAccelerationApplied_);
    }
#endif
    menus_.setTouchControls(touchControlsWanted());

#ifdef __EMSCRIPTEN__
    if (canvasCheckContexts() == CanvasContexts::Recoverable) {
        dropCanvasCaches();
        canvasRecoverContexts();
    }
    if (ui::prepareTextAtlas()) chatTranscript_.reset();
#endif
    Canvas& canvas = window_.canvas();
    canvas.resetTransform();
    const double density = window_.uiScale();
    const float uiScale = static_cast<float>(density);
    canvas.scale(uiScale, uiScale);

#ifdef __EMSCRIPTEN__
    // Resize the view immediately, but reuse the terrain and minimap until
    // the drag settles. Both already blit into the live screen rectangle.
    if (density != lastUiScale_) {
        lastUiScale_ = density;
        lastScaleChange_ = timeSeconds_;
    }
    if (cacheDensity_ == 0.0 || timeSeconds_ - lastScaleChange_ >= 0.1) cacheDensity_ = density;
    renderer_.setTerrainCacheDensity(static_cast<float>(cacheDensity_));
#else
    cacheDensity_ = density;
#endif

    // Lift the focused field just above the phone keyboard. Snap to device
    // pixels so text stays sharp, and clear the strip exposed at the bottom.
    double target = 0.0;
    Rect focused;
    const double overlap = window_.softKeyboardOverlap();
    if (overlap > 0 && ui::TextFieldRegions::instance().lastFocused(focused)) {
        target = ui::keyboardLift(focused, window_.height(), overlap, kKeyboardLiftMargin);
    }
    if (config_.screenshotAfterFrames > 0)
        keyboardLift_ = target;
    else
        easeToward(keyboardLift_, target, kKeyboardLiftEaseSeconds);
    if (keyboardLift_ < 0.5 && target == 0.0) keyboardLift_ = 0.0;
    const double lift = uiScale > 0 ? std::round(keyboardLift_ * uiScale) / uiScale : 0.0;
    window_.setViewLift(lift);
    if (lift > 0) {
        const float w = static_cast<float>(window_.width());
        const float h = static_cast<float>(window_.height());
        canvas.clearRect(0.0f, h - static_cast<float>(lift), w, static_cast<float>(lift) + 1.0f);
        canvas.translate(0.0f, static_cast<float>(-lift));
    }
    camera_.setViewport(window_.width(), window_.height());
    return canvas;
}

// Update the touch controls.
// Time O(T), space O(S) (including update() and releaseLost()).
void App::updateTouchControls(double dt) {
    mobile_.layout(window_.width(), window_.height(),
                   inGameLoadoutBarHeight(menus_.settings().classicLoadoutBar, window_.width()),
                   window_.unitsPerPoint());
    if (touchControlsVisible()) {
        mobile_.update(window_.touchEvents());
        mobile_.releaseLost(window_.touches());
        mobile_.advance(dt);
    } else {
        mobile_.reset();
    }
    mobile_.setAdminCursor(adminCursorEquipped());
    if (touchControlsVisible() && adminCursorEquipped() && !chatOpen_ &&
        (menus_.open() == MenuId::None)) {
        // Check whether the pointer is free for gameplay.
        // Callback time O(buttons), space O(1).
        adminTouch_.update(window_.touchEvents(), [this](Vec2 at) {
            return !mobile_.hits(at.x, at.y) && !menus_.capturesMouse(at) &&
                   !tutorial_.capturesMouse(at);
        });
        adminTouch_.releaseLost(window_.touches());
    } else
        adminTouch_.reset();

    if (showingWorld()) {
        ui::Tutorial::Gestures gestures;
        ui::MobileControls::Stick stick;
        gestures.moved = touchControlsVisible() && mobile_.stick(stick);
        gestures.extended = touchControlsVisible() && mobile_.attackPressed();
        gestures.inventoryOpen = menus_.open() == MenuId::Inventory;
        gestures.craftingOpen = menus_.open() == MenuId::Crafting;
        tutorial_.noteGestures(gestures);
        tutorial_.update(window_, menus_.settings(), net_.profile(), timeSeconds_);
    }
}

// Update the world view.
// Time O(n^2), space O(1).
void App::updateWorldView(double easeStep) {
    const bool teleported = net_.takeTeleported();
    if (showingWorld()) {
        if (teleported) beginTeleportIris();
        net_.view().easeTimeConstantSeconds = easeTimeConstant(menus_.settings().interpolation);
        net_.view().interpolate(renderClockMillis(), easeStep);
        // Never interpolate across two maps.
        Vec2 arrival;
        if (net_.takeRealmChange(arrival)) {
            minimapStatic_.reset();
            minimapStaticGlow_.reset();
            endlessMinimap_.clear();
            net_.view().snapAll();
            followCamera(arrival);
        }
    }

    const bool snap = !showingWorld() || config_.screenshotAfterFrames > 0;
    const double slide = (screen_ == Screen::Dead && deathCardVisible_) ? 1.0 : 0.0;
    const double vignette = lowHealthTarget();
    if (snap) {
        deathCardSlide_ = slide;
        lowHealthVignette_ = vignette;
    } else {
        easeToward(deathCardSlide_, slide, kDeathCardEaseSeconds);
        easeToward(lowHealthVignette_, vignette, kLowHealthVignetteEaseSeconds);
    }
}

// Update the screen.
// Time O(T), space O(S) (including updateConnecting() and updateLogin()).
void App::updateScreen(double dt) {
    if (showingWorld()) {
        if (window_.keyPressed(Key::F10)) hudHidden_ = !hudHidden_;
    } else {
        hudHidden_ = false;
    }

    if (window_.ctrlHeld() && window_.shiftHeld() && window_.keyPressed(Key::K)) {
        window_.setTitleBar(window_.titleBar() == TitleBar::System ? TitleBar::Custom
                                                                   : TitleBar::System);
    }

    // Before the chat's own keys and the menus', on whichever screen shows it.
    clickChatName();
    switch (screen_) {
        case Screen::Connecting:
            updateConnecting();
            break;
        case Screen::Login:
            updateLogin(dt);
            break;
        case Screen::Lobby:
            updateLobby();
            break;
        case Screen::Playing:
            updatePlaying(dt);
            break;
        case Screen::Dead:
            updateDead(dt);
            break;
        case Screen::Disconnected:
            break;
        case Screen::Replaced:
            updateSessionReplaced();
            break;
    }
    chatTabs_.fill(Rect{});
    chatTabChecks_.fill(Rect{});

    if (net_.haveSession() && timeSeconds_ >= nextProfileCheckSeconds_) {
        net_.sendProfileCheck();
        nextProfileCheckSeconds_ = timeSeconds_ + net::kProfileCheckMillis / 1000.0;
    }

    menus_.recordDebugSample(dt, net_);
}

// Update the render options.
// Time O(n^3), space O(bytes).
double App::updateRenderOptions(bool inWorld) {
    renderer_.options = menus_.settings().render;
    const bool altHeld = window_.keyDown(Key::LeftAlt) || window_.keyDown(Key::RightAlt);
    renderer_.options.rarityGlow = altHeld;
    renderer_.options.handles = altHeld;
    camera_.userZoom = menus_.settings().zoom * kDefaultCameraZoom;

    // Ease zoom in log space so doubling and halving take the same time.
    const double loadoutZoomTarget = loadoutCameraZoom(net_.profile(), content());
    if (!inWorld || !menus_.settings().antennaeZoomAnimation || !(camera_.loadoutZoom > 0.0) ||
        !(loadoutZoomTarget > 0.0)) {
        camera_.loadoutZoom = loadoutZoomTarget;
    } else {
        double logZoom = std::log(camera_.loadoutZoom);
        easeToward(logZoom, std::log(loadoutZoomTarget), kLoadoutZoomEaseSeconds);
        camera_.loadoutZoom = std::exp(logZoom);
        if (std::fabs(camera_.loadoutZoom / loadoutZoomTarget - 1.0) < 1e-3) {
            camera_.loadoutZoom = loadoutZoomTarget;
        }
    }
    return loadoutZoomTarget;
}

// Respond to menu actions.
// Time O(T), space O(S) (including nearbyNpc() and leaveToTitle()).
void App::handleMenuRequests(bool inWorld) {
    menus_.setInGame(inWorld);
    // NPCs check the player's own position. Admins steering a different
    // flower can't use the NPC next to that flower.
    const bool standingSomewhere =
        screen_ == Screen::Playing && net_.selfPlaced() && !net_.controllingFlower();
    menus_.setNearbyNpc(standingSomewhere ? nearbyNpc(net_.view().selfDrawnPosition()) : NearbyNpc{});
    if (menus_.takeExitRequest() && inWorld) leaveToTitle();
    if (menus_.takeLogoutRequest()) logout();
    if (const std::string partner = menus_.takeWhisperRequest(); !partner.empty()) {
        openWhisperTo(partner);
    }
    if (menus_.takeDummyDpsClearRequest()) renderer_.clearDummyDps();
    if (menus_.takeAdminGrantRequest() && config_.setAdmin) {
        adminToggleTarget_ = !net_.isSkinAdmin();
        adminTogglePending_ = true;
    }
    if (adminTogglePending_ && config_.setAdmin && !net_.sessionToken().empty()) {
        const bool changed = config_.setAdmin(net_.sessionToken(), adminToggleTarget_);
        adminTogglePending_ = false;
        if (!changed) {
            net_.addSystemMessage("Local admin could not be changed. Sign in and try again.");
        }
    }
    if (std::optional<CreationRequest> request = menus_.takeCreationRequest();
        request && config_.addCreation) {
        std::string message;
        if (net_.sessionToken().empty()) {
            message = "Sign in first: the new content goes into your own game.";
        } else {
            config_.addCreation(net_.sessionToken(), request->kind, request->id, request->entry,
                                message);
        }
        if (!message.empty()) net_.addLocalChat("Skins", message);
    }
}

// Start the draw.
// Time O(items * bytes), space O(bytes).
void App::beginDraw() {
    chatBox_ = {};
    chatDeleteButtons_.clear();
    chatNameHits_.clear();
    if (!chatOpen_ || chatSuggestion_ >= 0 || timeSeconds_ >= chatDeleteUntil_ || !net_.haveSession() ||
        (!net_.isSkinAdmin() && !net_.isChatModerator())) {
        chatDeletePending_ = 0;
    }
    // Nor do the panels and the petal bar under the AFK check's card answer.
    menus_.setPointerBlocked(contextMenu_.contains({window_.mouseX(), window_.mouseY()}) ||
                             afk_view::capturesMouse(window_.mouseX(), window_.mouseY()));
#ifdef __EMSCRIPTEN__
    canvasPhaseMark_ = canvasOpsEmitted();
#endif
}

// Prepare the world for rendering.
// Time O(T), space O(S) (including tallyRunLoot() and applyLootAdjustments()).
Vec2 App::prepareWorld(double dt, double zoomTarget) {
    tallyRunLoot();
    applyLootAdjustments();
    renderer_.ingestEvents(net_.view());
    renderer_.update(dt);
    net_.ageChatBubbles(dt);
    const Vec2 selfDrawn = net_.selfPlaced() ? net_.view().selfDrawnPosition() : net_.arrival();
    followCamera(selfDrawn);
    prepareDarkness(selfDrawn);
    renderer_.setRift(net_.rift().open, net_.rift().realm, net_.rift().position, net_.rift().radius);
    renderer_.setWaveBiome(net_.trial().known ? net_.trial().biome : net_.wave().biome);
    renderer_.setWaveRadius(net_.trial().known ? net_.trial().radius : net_.wave().radius);
    prepareZoomCache(zoomTarget);
    return selfDrawn;
}

// Prepare the terrain cache for a zoom change.
// Time O(n^3), space O(bytes).
void App::prepareZoomCache(double target) {
    // Warm the cache for the other loadout first, then the widest zoom we own.
    const bool easing = target > 0.0 && camera_.loadoutZoom != target;
    renderer_.setZoomEasingTarget(easing ? camera_.userZoom * target : 0.0);
    const double swapped = swappedRowCameraZoom(net_.profile(), content());
    double ahead = swapped != target ? swapped : 0.0;
    if (ahead == 0.0 && !easing) {
        const double owned = bestOwnedCameraZoom(net_.profile(), content());
        if (target > 0.0 && owned < target) ahead = owned;
    }
    renderer_.setAnticipatedZoom(ahead > 0.0 ? camera_.userZoom * ahead : 0.0);
    setArtCacheZoomEasing(easing || cacheDensity_ != window_.uiScale());
}

// Render the world overlays.
// Time O(n^3), space O(height).
void App::drawWorldOverlays(Canvas& canvas) {
    drawDarkness(canvas);
    if (screen_ == Screen::Dead) {
        const double dim = deathCardVisible_ ? 1.0 : deathCardSlide_;
        if (dim > 0.01) {
            setFill(canvas, kDeathWashColor, kDeathWashAlpha * dim);
            canvas.fillRect(0, 0, static_cast<float>(canvas.width()),
                            static_cast<float>(canvas.height()));
        }
    }
    drawLowHealthVignette(canvas);
}

// Render the game panels.
// Time O(T), space O(S) (including drawChat() and drawWorldMap()).
void App::drawGamePanels(Canvas& canvas, double dt) {
    const MenuId open = menus_.open();
    const bool panelHidesChat = open == MenuId::Inventory || open == MenuId::Crafting;
    if (menus_.settings().showChat && !panelHidesChat && !hudHidden_) {
        drawChat(canvas, timeSeconds_);
    }
    // Update the death card.
    // Callback time O(T), space O(S) (including drawDeathCard() and drawRunLoot()).
    const auto deathCard = [&] {
        if (deathCardSlide_ > 0.01) {
            drawDeathCard(canvas, timeSeconds_);
            drawRunLoot(canvas, timeSeconds_);
        }
    };
    if (hudHidden_) {
        menus_.forgetHitAreas();
        deathCard();
    } else if (worldMapOpen_ && screen_ == Screen::Playing) {
        menus_.forgetHitAreas();
        drawWorldMap(canvas);
    } else {
        menus_.render(canvas, window_, net_, sprites_, renderer_, timeSeconds_, dt, deathCard);
    }
    if (connectionLost()) drawDisconnectBanner(canvas);
    if (statsVisible() && !hudHidden_) drawStatsCounters(canvas, false);
    if (!hudHidden_) drawConsoleLogs(canvas, true);
    if (!hudHidden_)
        tutorial_.draw(canvas, menus_.open() != MenuId::Crafting
                                   ? Rect{}
                                   : menus_.craftPanelBounds(window_.width(), window_.height()));
#ifdef __EMSCRIPTEN__
    if (!hudHidden_) drawPushNotice(canvas, window_.width());
#endif
    // Over everything, the HUD hidden or not: it can be anywhere on the screen,
    // and a player who cannot see all of it is kicked for it.
    drawAfkCheck(canvas);
}

// Render the title panels.
// Time O(T), space O(S) (including drawTitleBackground() and drawLogin()).
void App::drawTitlePanels(Canvas& canvas, double dt) {
    drawTitleBackground(canvas, timeSeconds_);
    if (screen_ == Screen::Login) {
        drawLogin(canvas, timeSeconds_);
        menus_.renderStripOnly(canvas, window_, timeSeconds_);
    } else if (screen_ == Screen::Lobby && net_.joinPending()) {
        drawLoading(canvas, timeSeconds_);
    } else if (screen_ == Screen::Lobby) {
        drawLobby(canvas, timeSeconds_);
        drawAdminAnnouncement(canvas);
        drawDailyStreak(canvas, timeSeconds_);
        if (trialPickerOpen_) {
            drawTrialPicker(canvas);
        } else {
            menus_.render(canvas, window_, net_, sprites_, renderer_, timeSeconds_, dt);
        }
    } else if (screen_ == Screen::Replaced)
        drawSessionReplaced(canvas, timeSeconds_);
    else
        drawConnectionState(canvas, timeSeconds_);
    if ((screen_ == Screen::Login || screen_ == Screen::Lobby) && connectionLost()) {
        drawDisconnectBanner(canvas);
    }
    drawConsoleLogs(canvas, false);
#ifdef __EMSCRIPTEN__
    drawPushNotice(canvas, window_.width());
#endif
}

// Send a ping when the timer expires.
// Time O(bytes + frames), space O(bytes).
void App::pingIfDue() {
    const NetClient::Status status = net_.status();
    const bool socketUp = status == NetClient::Status::Ready || status == NetClient::Status::LoggedIn ||
                          status == NetClient::Status::Playing;
    if (socketUp && timeSeconds_ >= nextPingSeconds_) {
        net_.sendPing();
        nextPingSeconds_ = timeSeconds_ + 1.0;
    }
}

// Collect the canvas stats.
// Time O(items), space O(1).
void App::collectCanvasStats() {
#ifdef __EMSCRIPTEN__
    markPhaseOps(OpPhase::Other);
    const MenuSystem::OpCounts menuOps = menus_.takeOpCounts();
    menuStripAccum_ += menuOps.strip;
    menuBarAccum_ += menuOps.bar;
    menuPanelAccum_ += menuOps.panel;
    {
        const int* byType = canvasOpTypeCounts();
        for (std::size_t i = 0; i < canvasTypeAccum_.size(); ++i) {
            canvasTypeAccum_[i] += byType[i];
        }
    }
    const CanvasFrameStats stream = canvasTakeFrameStats();
    sectionCanvas_.accumMillis += stream.flushMillis;
    if (stream.flushMillis > sectionCanvas_.windowPeakMillis) {
        sectionCanvas_.windowPeakMillis = stream.flushMillis;
    }
    canvasOpAccum_ += stream.ops;
    canvasOpsLast_ = stream.ops;
    canvasBatchAccum_ += stream.batches;
#endif
}

} // namespace flix
