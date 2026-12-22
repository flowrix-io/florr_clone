// A live game, minus its overlays: what this client sends, and what it does
// when the body it was sending for dies.
//
// The input frame is the only thing a movement key produces -- nothing local
// acts on it, because the drawn flower is the server's position eased (see
// client/interpolation.h) -- and it is produced at the simulation rate rather
// than once per rendered frame, so a 144Hz client is not simulated for six
// times what a 25Hz one is.
//
// Death is the other half. The card is a screen of its own (Screen::Dead)
// rather than a dialog, because everything under it keeps running: the world
// dims but still draws, the HUD and the panels stay at full brightness, and
// Close leaves the player dead with the card gone -- its dim and its Enter
// shortcut with it.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/afk_view.h"
#include "client/app.h"

#include <algorithm>
#include <cstdint>
#include <cmath>
#include <string>
#include <vector>

#include "client/ui/draw.h"
#include "client/ui/item_tile.h"
#include "client/ui/menu_style.h"
#include "shared/game/constants.h"
#include "shared/game/waves.h"

namespace flix {

using namespace flix::ui;

namespace {

/// The death card's geometry, so the paint and the hit test cannot drift.
///
/// Laid out to death_ui_screenshot.png, which is 1:1 with design units (its
/// loadout slots are this build's 70 across). Everything hangs off the dead
/// flower, and the flower sits on the screen's centre -- exactly over the
/// corpse the camera is pinned to -- so each row is an offset from it rather
/// than a place in a stack. Text rows are given by the middle of their glyphs,
/// which is where ui::text centres a line.
struct DeathCard {
    Vec2 destroyedBy; ///< centre of "You were destroyed by:"
    Vec2 killer;      ///< centre of the killer's name
    Vec2 flower;      ///< centre of the dead flower
    Rect continueBox;
    Rect closeBox;
};

constexpr double kDeathDestroyedBySize = 18.0;
constexpr double kDeathDestroyedByY = -118.5;
constexpr double kDeathKillerSize = 24.0;
constexpr double kDeathKillerY = -89.0;

/// The dead flower, at this times its 25-unit art: its yellow is 35 across
/// the radius in the screenshot, and the art's is 23.5.
constexpr double kDeathFlowerScale = 1.49;
constexpr double kDeathFlowerTilt = -0.2;
/// A frown: the face's curve control, where the living flower's 15 smiles.
constexpr double kDeathFlowerMouth = 5.0;
// Draw the top half of the ring behind the flower and the bottom half in front.
constexpr double kDeathRingX = 44.0;
constexpr double kDeathRingY = 29.0;
constexpr double kDeathRingPhase = 0.96;

/// Continue is a gardn button: a 132x40 box under a 6-unit rim at 0.8 of its
/// fill, which button() derives, in gardn's button green (DeathScreen.cc
/// 0xff1dd129) -- kAccent. Close is the same button, smaller and grey.
constexpr double kDeathContinueY = 95.0;
constexpr double kDeathContinueWidth = 132.0;
constexpr double kDeathContinueHeight = 40.0;
constexpr double kDeathContinueRim = 6.0;
constexpr double kDeathContinueRadius = 4.0;
constexpr double kDeathContinueTextSize = 24.0;
constexpr std::uint32_t kDeathContinueFill = kAccent;
constexpr double kDeathCloseY = 140.0;
constexpr double kDeathCloseWidth = 68.0;
constexpr double kDeathCloseHeight = 24.0;
constexpr double kDeathCloseRim = 4.0;
constexpr double kDeathCloseRadius = 3.0;
constexpr double kDeathCloseTextSize = 16.0;
constexpr std::uint32_t kDeathCloseFill = 0x666666u;

/// How far the card reaches below the flower: Close's box and half its rim.
constexpr double kDeathCardBelow = kDeathCloseY + kDeathCloseHeight * 0.5 + kDeathCloseRim * 0.5;

/// How far past the top edge the parked card's last row sits. The card stops
/// being painted at a slide of 0.01, still 1% short of parked, and that 1%
/// must not bring Close's rim back onto the screen.
constexpr double kDeathParkClearance = 16.0;

/// flooooio's scale for its 1300x650 layout at this game's 1920x1080 design size,
/// which every size in the wave HUD below is written against.
constexpr double kWaveUi = 1080.0 / 650.0;

// At zero the card sits above the screen. At one it rests in its final position.
// Lay out the death card.
// Time O(1), space O(1).
DeathCard deathCardLayout(double width, double height, double slide) {
    const double park = std::max(height * 0.6, height * 0.5 + kDeathCardBelow + kDeathParkClearance);
    const Vec2 flower{width * 0.5, height * 0.5 + (slide - 1.0) * park};

    DeathCard card;
    card.flower = flower;
    card.destroyedBy = {flower.x, flower.y + kDeathDestroyedByY};
    card.killer = {flower.x, flower.y + kDeathKillerY};
    card.continueBox = {flower.x - kDeathContinueWidth * 0.5,
                        flower.y + kDeathContinueY - kDeathContinueHeight * 0.5, kDeathContinueWidth,
                        kDeathContinueHeight};
    card.closeBox = {flower.x - kDeathCloseWidth * 0.5,
                     flower.y + kDeathCloseY - kDeathCloseHeight * 0.5, kDeathCloseWidth,
                     kDeathCloseHeight};
    return card;
}

// Show one icon per equipped slot, even for petals made of several pieces.
// Render the death flower.
// Time O(items + T), space O(items + S) (amortized).
void drawDeathFlower(Canvas& canvas, const WorldRenderer& renderer, const SpriteCache& sprites,
                     const std::vector<Profile::Slot>& loadout, const std::string& skinId, Vec2 centre,
                     double time) {
    struct Seat {
        std::uint16_t petal;
        Rarity rarity;
    };
    std::vector<Seat> ring;
    std::uint16_t equipFlags = EquipNone;
    const std::size_t active = std::min(loadout.size(), static_cast<std::size_t>(kLoadoutActiveSlots));
    for (std::size_t i = 0; i < active; ++i) {
        const Profile::Slot& slot = loadout[i];
        if (slot.empty() || slot.petalIndex >= content().petalCount()) continue;
        const PetalConfig& config = content().petal(slot.petalIndex);
        if (config.count > 0 && !config.hidden) ring.push_back({slot.petalIndex, slot.rarity});
        equipFlags |= config.equipFlags;
    }

    canvas.save();
    canvas.translate(static_cast<float>(centre.x), static_cast<float>(centre.y));
    canvas.scale(static_cast<float>(kDeathFlowerScale), static_cast<float>(kDeathFlowerScale));
    // Render the seats.
    // Callback time O(items + T), space O(S) (including drawPetalCluster()).
    const auto paintSeats = [&](bool front) {
        for (std::size_t i = 0; i < ring.size(); ++i) {
            const double angle =
                kTau * static_cast<double>(i) / static_cast<double>(ring.size()) + kDeathRingPhase;
            const double y = std::sin(angle) * kDeathRingY;
            if ((y > 0.0) != front) continue;
            const PetalStats stats = content().petalStats(ring[i].petal, ring[i].rarity);
            drawPetalCluster(canvas, sprites, ring[i].petal, ring[i].rarity, stats.size, 1,
                             std::cos(angle) * kDeathRingX, y, 0.0, time);
        }
    };
    paintSeats(false);
    canvas.save();
    canvas.rotate(static_cast<float>(kDeathFlowerTilt));
    renderer.drawDeadFlower(canvas, equipFlags, kDeathFlowerMouth, time, skinId);
    canvas.restore();
    paintSeats(true);
    canvas.restore();
}

} // namespace

// Check whether the admin cursor is equipped.
// Time O(items * bytes), space O(bytes).
bool App::adminCursorEquipped() const {
    if (!net_.isSkinAdmin()) return false;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const EquippedPetal slot = net_.profile().equipped(content(), i);
        if (!slot.empty() && slot.rarity == Rarity::Admin &&
            content().petal(slot.configIndex).id == "cursor")
            return true;
    }
    return false;
}

// Send the current controls to the server.
// Time O(T), space O(S) (including adminCursorEquipped() and overTextLastFrame()).
void App::sendInputFrame(double dt) {
    net::InputFrame input;
    input.sequence = ++inputSequence_;

    // What the camera actually draws, in world units rather than pixels: the
    // render scales by userZoom, so zooming out shows more world through the
    // same window and the server has to widen what it streams to match. It
    // rides every frame, including the menu-open one below, so a resize or a
    // wheel zoom takes effect on the next tick rather than at the next join.
    const double zoom = camera_.zoom() > 1e-6 ? camera_.zoom() : 1.0;
    input.viewportWidth =
        static_cast<std::uint16_t>(std::min(65535.0, std::round(window_.width() / zoom)));
    input.viewportHeight =
        static_cast<std::uint16_t>(std::min(65535.0, std::round(window_.height() / zoom)));

    // An open menu owns the POINTER, and only the pointer. Steering toward a
    // cursor that is over a panel to drag an item around would send the flower
    // running at whatever slot the hand happened to stop on, so the cursor half
    // -- and the mouse buttons with it -- goes quiet while a panel is up. The
    // movement keys are not the menu's to take: they aim at nothing, cost the
    // open panel nothing, and being frozen in place with the inventory up is
    // how a player gets eaten. They still stop for the one thing that really is
    // typing -- a focused field, which keyboardCaptured() answers for below.
    // The Infinite's fullscreen map owns the pointer the same way.
    const bool menuOpen = menus_.anyOpen() || worldMapOpen_ || worldMapHoldsPointer_;

    // Held keys take priority over steering with the mouse. Arrow keys always work alongside
    // the custom movement keys.
    const ClientSettings& settings = menus_.settings();
    Vec2 keyboard{0, 0};
    // Typing in chat or a panel leaves mouse steering available.
    if (!keyboardCaptured()) {
        if (boundKeyDown(window_, settings.controlKey(ControlAction::MoveUp)) ||
            window_.keyDown(Key::Up)) {
            keyboard.y -= 1;
        }
        if (boundKeyDown(window_, settings.controlKey(ControlAction::MoveDown)) ||
            window_.keyDown(Key::Down)) {
            keyboard.y += 1;
        }
        if (boundKeyDown(window_, settings.controlKey(ControlAction::MoveLeft)) ||
            window_.keyDown(Key::Left)) {
            keyboard.x -= 1;
        }
        if (boundKeyDown(window_, settings.controlKey(ControlAction::MoveRight)) ||
            window_.keyDown(Key::Right)) {
            keyboard.x += 1;
        }
    }

    const Vec2 cursorWorld = camera_.screenToWorld({window_.mouseX(), window_.mouseY()});
    const Vec2 toCursor = cursorWorld - net_.view().selfDrawnPosition();

    // The on-screen stick, when there is one. It REPLACES the cursor half
    // rather than joining it: with touch controls up the pointer is wherever
    // the last tap landed, and letting that steer would send the flower
    // running at whatever was last pressed for as long as nobody tapped
    // anywhere else.
    const bool touchControls = touchControlsVisible();
    ui::MobileControls::Stick stick;
    const bool stickPushed = touchControls && mobile_.stick(stick);

    if (keyboard.lengthSq() > 0) {
        const Vec2 direction = keyboard.normalized();
        input.moveAngle = direction.angle();
        input.moveStrength = 1.0;
    } else if (stickPushed) {
        // Deflection straight to speed, no floor: the same law the cursor
        // follows, measured against the base radius instead of a distance.
        input.moveAngle = stick.direction.angle();
        input.moveStrength = stick.magnitude;
    } else if (settings.useMouseControls && !touchControls && !menuOpen) {
        const double distance = toCursor.length();
        input.moveAngle = distance > 1e-6 ? toCursor.angle() : 0.0;
        input.moveStrength = std::min(1.0, distance / kFullSpeedCursorDistance);
    } else {
        // Standing still is a decision, not a gap: with the cursor half off,
        // a frame with no key held has to say "no movement" rather than leave
        // the last angle to be read as one.
        input.moveAngle = 0.0;
        input.moveStrength = 0.0;
    }

    // Aim follows the cursor, even under keyboard movement: where the petals
    // point and where you walk are separate decisions. A thumb cannot make
    // that second decision -- there is no second pointer to make it with --
    // so a pushed stick aims as well as moves, and a centred one leaves the
    // aim where it last was rather than snapping it to a stale tap.
    //
    // The distance rides with the angle, for a worn cursor's pets. A stick has
    // no distance of its own, so it reaches as far as the cursor law it moves
    // by: full deflection is kFullSpeedCursorDistance ahead of the flower.
    // Aim the distance.
    // Callback time O(1), space O(1).
    const auto aimDistance = [](double distance) {
        return static_cast<std::uint16_t>(std::clamp(std::round(distance), 0.0, 65535.0));
    };
    if (touchControls && adminCursorEquipped() && adminTouch_.hasPointer()) {
        const Vec2 at = camera_.screenToWorld(adminTouch_.position()) - net_.view().selfDrawnPosition();
        input.aimAngle = at.angle();
        input.aimDistance = aimDistance(at.length());
    } else if (stickPushed) {
        input.aimAngle = stick.direction.angle();
        input.aimDistance = aimDistance(stick.magnitude * kFullSpeedCursorDistance);
    }
    // A pointer parked on an open panel is not an aim, for the same reason it
    // is not a heading: hold the last one rather than pointing the petals at
    // whichever slot the hand stopped over.
    else if (menuOpen) {
        input.aimAngle = lastAimAngle_;
        input.aimDistance = lastAimDistance_;
    } else if (!touchControls) {
        input.aimAngle = toCursor.lengthSq() > 1e-12 ? toCursor.angle() : 0.0;
        input.aimDistance = aimDistance(toCursor.length());
    } else {
        input.aimAngle = lastAimAngle_;
        input.aimDistance = lastAimDistance_;
    }
    lastAimAngle_ = input.aimAngle;
    lastAimDistance_ = input.aimDistance;

    const bool adminCursor = adminCursorEquipped();
    const AdminCursorChord adminChord = adminCursorChord(window_, adminCursor);
    const Vec2 pointer{window_.mouseX(), window_.mouseY()};
    // A press that landed on a line of chat is a text selection, not a swing.
    // Checked against the PREVIOUS frame's runs because this pass runs before
    // anything has been painted, and only on the press itself -- a hover that
    // blocked the attack would make the whole lower-left corner unshootable.
    ui::TextSelect& selectable = ui::TextSelect::instance();
    const bool textDrag = selectable.dragging() || (window_.mousePressed(MouseButton::Left) &&
                                                    selectable.overTextLastFrame(pointer));
    // What the player is HOLDING, before the invert settings flip it.
    bool attackHeld = false;
    bool defendHeld = false;
    // The squad invite card is a control, not a place to swing at.
    const bool overInvite = squadInviteShown() && hit(squadInviteLayout().card, pointer);
    // Nor is the Checkpoints dropdown under the minimap.
    const bool overCheckpointsUi = overCheckpoints(pointer);
    // Nor is the AFK check's card.
    const bool overAfkCheck = afk_view::capturesMouse(pointer.x, pointer.y);
    if (!chatOpen_ && !menuOpen && !textDrag && !overInvite && !overCheckpointsUi && !overAfkCheck &&
        !menus_.capturesMouse(pointer) &&
        !tutorial_.capturesMouse(pointer)) {
        // Pointer actions and explicit admin chords are rechecked against
        // server-held authority and the worn petal.
        if (window_.mouseDown(MouseButton::Left)) input.flags |= net::InputAdminDrag;
        if (adminChord != AdminCursorChord::None) input.moveStrength = 0;
        if (adminChord == AdminCursorChord::Kill) input.flags |= net::InputAdminKill;
        if (adminChord == AdminCursorChord::Teleport) input.flags |= net::InputAdminTeleport;
        if ((!adminCursor && window_.mouseDown(MouseButton::Left)) ||
            (adminChord == AdminCursorChord::None &&
             boundKeyDown(window_, settings.controlKey(ControlAction::ExtendPetals)))) {
            attackHeld = true;
        }
        if (window_.mouseDown(MouseButton::Right) ||
            (adminChord == AdminCursorChord::None &&
             boundKeyDown(window_, settings.controlKey(ControlAction::RetractPetals)))) {
            defendHeld = true;
        }
    }
    // Outside that guard on purpose: the two on-screen buttons are their own
    // contacts and answer for themselves. None of what the guard is about --
    // a press that landed on a panel, on a line of chat, or on the tutorial
    // card -- can be true of a finger the stick's own hit test claimed.
    if (touchControls) {
        if (adminCursor) {
            if (adminTouch_.held()) input.flags |= net::InputAdminDrag;
            if (adminTouch_.hasPointer() && mobile_.attackPressed()) input.flags |= net::InputAdminKill;
            if (adminTouch_.hasPointer() && mobile_.retractPressed())
                input.flags |= net::InputAdminTeleport;
        } else {
            if (mobile_.attackPressed()) attackHeld = true;
            if (mobile_.retractPressed()) defendHeld = true;
        }
    }
    // Invert Attack / Invert Defend: the action is on until it is held. Not
    // while an admin chord is down -- those keys are the chord's, not a swing.
    if (adminChord == AdminCursorChord::None) {
        if (settings.invertAttack) attackHeld = !attackHeld;
        if (settings.invertDefend) defendHeld = !defendHeld;
    }
    if (attackHeld) input.flags |= net::InputAttack;
    if (defendHeld) input.flags |= net::InputDefend;
    // Told to the server as well, for the half of a split flower that is not
    // being steered: it stands as this flower would with nothing held.
    if (settings.invertAttack) input.flags |= net::InputInvertAttack;
    if (settings.invertDefend) input.flags |= net::InputInvertDefend;

    net_.sendInput(input);
    net_.setMobDamageBoardPrefs(settings.showMobDamageBoard, settings.showMobDamageBoardSuper);
    net_.setExploring(settings.exploreInfinite);
}

// Update the game while the player is alive.
// Time O(T), space O(S) (including updateWorldMap() and celebrateDiscoveries()).
void App::updatePlaying(double dt) {
    // Outside the chat branch below for the reason the other on-screen buttons
    // are outside sendInputFrame's guard: a finger on a button is not a
    // keystroke being typed into the chat line.
    if (mobile_.takeRowSwap()) menus_.requestLoadoutRowSwap();
    // Held instead of tapped, it is the L key held down.
    if (mobile_.rowSwapLongPressed()) menus_.showPresetBank(1);
    // The minimap opens the fullscreen map; while that is up it has every
    // press, key and wheel -- including on the frame it closes, so the Escape
    // that shut it does not also open the settings -- and the invite card and
    // the dropdown under the minimap are behind it.
    const bool worldMapUp = updateWorldMap();
    // This flower's fresh discoveries, for the minimap and the map to show.
    celebrateDiscoveries();
    if (!worldMapUp) {
        pressSquadInvite();
        updateCheckpoints();
        // What the map would open on, baked ahead so it opens drawn.
        prebakeWorldMap();
    }

    const NetClient::TrialView& trial = net_.trial();
    if (isTrialRealm(net_.view().realm()) && trial.known && trial.phase == TrialPhase::Preparing &&
        window_.mouseReleased(MouseButton::Left)) {
        const Vec2 mouse{window_.mouseX(), window_.mouseY()};
        if (trialStartButton_.w > 0.0 && hit(trialStartButton_, mouse) &&
            !menus_.capturesMouse(mouse) && !tutorial_.capturesMouse(mouse)) {
            net_.startTrialChamber();
        }
    }

    // Chat swallows the keyboard while open, or typing would also drive the
    // flower and trip every hotkey.
    if (chatOpen_ && !menus_.wantsText()) {
        editChatLine();
    } else if (!worldMapUp) {
        // The menus get first refusal on the keyboard: a hotkey they claim is
        // not also a chat key. Escape is one of theirs now -- it opens the
        // settings panel and no longer leaves the game, which is the red exit
        // button in the top strip's job alone.
        const bool consumed = menus_.handleKeys(window_, adminCursorEquipped());
        if (!consumed) {
            if (chatSlashPressed()) {
                openChatWithSlash();
            } else if (boundKeyPressed(window_, menus_.settings().controlKey(ControlAction::Chat)) ||
                       pressedChatBox()) {
                chatOpen_ = true;
            }
        }
    }

    // Every frame, as far as net::kInputsPerSecond: a 144 Hz client must not get
    // more than twice the inputs of a 60 Hz one. A frame a little short of the
    // step still sends, and owes the difference, so that a 60 Hz display's
    // timing noise does not have it skip a frame and send twice on the next.
    // Never more than one: the server steers by the newest, so a stalled frame
    // has nothing to catch up on.
    inputAccumulator_ += dt;
    const double step = 1.0 / net::kInputsPerSecond;
    if (inputAccumulator_ >= step * 0.75) {
        inputAccumulator_ = std::min(inputAccumulator_ - step, step);
        sendInputFrame(step);
    }

    // The wheel zooms the camera unless a panel -- or the tutorial box, which
    // is a DOM element and eats the event before the canvas -- is over it, and
    // unless the transcript took it to read back through itself.
    if (!worldMapUp && !scrollChat() && !menus_.capturesMouse({window_.mouseX(), window_.mouseY()}) &&
        !tutorial_.capturesMouse({window_.mouseX(), window_.mouseY()})) {
        menus_.settings().zoom =
            clamp(menus_.settings().zoom + window_.wheelDelta() * 0.05, kMinZoom, kMaxZoom);
    }
}

// Update the death screen.
// Time O(T), space O(S) (including pressSquadInvite() and scrollChat()).
void App::updateDead(double dt) {
    (void)dt;
    worldMapOpen_ = false;
    // The HUD, and the invite card under it, stay up behind the death card.
    if (pressSquadInvite()) return;
    // The transcript keeps drawing over the dimmed world, so it keeps
    // scrolling. There is no camera zoom to lose the wheel to here, so nothing
    // hangs on the answer.
    scrollChat();
    // Chat swallows the keyboard while it is open, as it does in the living
    // game. Not returned from -- a click on Continue or Close closes the line
    // AND presses the button, which is one click, not two.
    if (chatOpen_ && !menus_.wantsText()) {
        editChatLine();
    } else if (chatSlashPressed()) {
        openChatWithSlash();
    } else if (pressedChatBox() || window_.keyPressed(Key::Enter)) {
        // Enter is chat's, card or no card: Continue has no key, and the slot
        // under the dimmed world still says "Press Enter to chat...".
        chatOpen_ = true;
    }
    if (!deathCardVisible_) return;
    const bool inWaves = net_.view().realm() == kWavesRealm || isTrialRealm(net_.view().realm());

    // The card closes on press, so it never draws a pressed button.
    if (!window_.mousePressed(MouseButton::Left)) return;

    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    // The tutorial box is painted over the death card and swallows the click.
    if (tutorial_.capturesMouse(mouse) || menus_.pollCapturesMouse(mouse)) return;
    // The ANIMATED boxes, not the resting ones: a button is only where it is
    // painted, and during the slide-in that is on its way down the screen.
    const DeathCard card = deathCardLayout(window_.width(), window_.height(), deathCardSlide_);
    if (hit(card.continueBox, mouse)) {
        // In the waves there is nothing to continue to yet: the flower gets up
        // next wave, and until then the card is only in the way of watching.
        if (inWaves)
            deathCardVisible_ = false;
        else
            leaveToTitle();
        return;
    }
    // Close takes the card away -- it slides back up the way it came -- and
    // the world's dim fades out with it. The player stays dead, and the HUD
    // and the minimap keep drawing behind where it was.
    if (hit(card.closeBox, mouse)) deathCardVisible_ = false;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

/// The waves' gauge: an ink track with a coloured fill (and an optional red
/// one over it) and its label in the middle. Returns the gauge's height.
/// Render the wave gauge.
/// Time O(bytes + pixels), space O(bytes + pixels).
static double drawWaveGauge(Canvas& canvas, double middle, double y, double fill,
                            std::uint32_t fillColour, double red, const std::string& label) {
    const double gaugeWidth = 140.0 * kWaveUi;
    const double gaugeHeight = 12.0 * kWaveUi;
    const double left = middle - gaugeWidth * 0.5;
    const double lineY = y + gaugeHeight * 0.5;
    // Build the bar.
    // Callback time O(1), space O(1).
    const auto bar = [&](double fraction, double thickness, std::uint32_t colour) {
        const double value = std::clamp(fraction, 0.0, 1.0);
        canvas.setLineWidth(
            static_cast<float>(std::min(gaugeHeight * thickness, value * gaugeHeight * 50.0)));
        setStroke(canvas, colour);
        canvas.beginPath();
        canvas.moveTo(static_cast<float>(left), static_cast<float>(lineY));
        canvas.lineTo(static_cast<float>(left + gaugeWidth * value), static_cast<float>(lineY));
        canvas.stroke();
    };
    canvas.save();
    canvas.setGlobalAlpha(0.9f);
    canvas.setLineCap("round");
    canvas.setLineWidth(static_cast<float>(gaugeHeight));
    setStroke(canvas, kInk);
    canvas.beginPath();
    canvas.moveTo(static_cast<float>(left), static_cast<float>(lineY));
    canvas.lineTo(static_cast<float>(left + gaugeWidth), static_cast<float>(lineY));
    canvas.stroke();
    if (fill > 0.0) bar(fill, 0.75, fillColour);
    if (red > 0.0) bar(red, 0.6, 0xE32933u);
    canvas.restore();
    TextStyle gaugeStyle;
    gaugeStyle.size = gaugeHeight * 0.65;
    gaugeStyle.align = Align::Centre;
    text(canvas, label, middle, lineY, gaugeStyle);
    return gaugeHeight;
}

// Render the wave HUD.
// Time O(n^3 + T), space O(n + S) (amortized).
void App::drawWaveHud(Canvas& canvas, double time) {
    const NetClient::WaveView& wave = net_.wave();
    if (net_.view().realm() != kWavesRealm || !wave.known || net_.trial().known) return;
    const double width = canvas.width();
    const double height = canvas.height();
    const double middle = width * 0.5;

    // The biome over the gauge: UIGame's waveInformationContainer.
    double y = 30.0 * kWaveUi;
    TextStyle biomeStyle;
    biomeStyle.size = 16.0 * kWaveUi;
    biomeStyle.align = Align::Centre;
    text(canvas, waveBiomeInfo(wave.biome).label, middle, y + biomeStyle.size * 0.5, biomeStyle);
    y += biomeStyle.size + 4.0 * kWaveUi;

    // The server reports five times a second and the bar moves a few pixels a
    // second, so this is only to slide it down when a new wave resets it.
    const double dt = std::clamp(time - waveGaugeAt_, 0.0, 0.25);
    waveGaugeAt_ = time;
    const double ease = 1.0 - std::exp(-dt * 6.0);
    waveGaugeTimer_ += (wave.timer - waveGaugeTimer_) * ease;
    waveGaugeRed_ += (wave.redTimer - waveGaugeRed_) * ease;

    const double length = waveLength(wave.wave);
    const double gaugeHeight =
        drawWaveGauge(canvas, middle, y, waveGaugeTimer_ / length, waveBiomeInfo(wave.biome).gaugeColor,
                      waveGaugeRed_ / length, "Wave " + std::to_string(wave.wave));
    y += gaugeHeight + 8.0 * kWaveUi;

    // The mobs still up, one column per kind: UIGameWaveMobIcons, counted by
    // the server, where flooooio's counts only what its client has seen. A
    // kind's rarities are one stack, the rarest in front and each lower one
    // behind it a tenth of a tile further down, so an edge of each shows.
    // By kind, then by rarity: what the stacks below are built in the order of.
    std::vector<const NetClient::WaveView::Group*> sorted;
    for (const NetClient::WaveView::Group& group : wave.groups)
        sorted.push_back(&group);
    // Compare entries by mob index and rarity.
    // Callback time O(1), space O(1).
    std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) {
        return a->mobIndex != b->mobIndex ? a->mobIndex < b->mobIndex
                                          : rarityIndex(a->rarity) < rarityIndex(b->rarity);
    });
    std::vector<std::vector<const NetClient::WaveView::Group*>> columns;
    for (const NetClient::WaveView::Group* group : sorted) {
        if (columns.empty() || columns.back().front()->mobIndex != group->mobIndex) {
            columns.emplace_back();
        }
        columns.back().push_back(group);
    }
    const double icon = 30.0 * kWaveUi;
    const double columnStep = (30.0 + 10.0 + 1.0) * kWaveUi;
    const double stackStep = icon * 0.1;
    double x = middle - (static_cast<double>(columns.size()) * columnStep - (columnStep - icon)) * 0.5;
    for (const auto& column : columns) {
        // Ascending rarity, so back to front: the commonest goes down first,
        // lowest, and the rarest last, at the top.
        for (std::size_t i = 0; i < column.size(); ++i) {
            const NetClient::WaveView::Group* group = column[i];
            const double top = y + static_cast<double>(column.size() - 1 - i) * stackStep;
            setFill(canvas, rarityColor(group->rarity));
            canvas.beginPath();
            canvas.roundRect(static_cast<float>(x), static_cast<float>(top), static_cast<float>(icon),
                             static_cast<float>(icon), static_cast<float>(2.5 * kWaveUi));
            canvas.fill();
            setStroke(canvas, shade(rarityColor(group->rarity), kItemTilePlateShade));
            canvas.setLineWidth(static_cast<float>(2.0 * kWaveUi));
            canvas.stroke();
            const double radius = content().mobStats(group->mobIndex, Rarity::Common).radius;
            sprites_.drawMobPicture(canvas, group->mobIndex, group->rarity, x + icon * 0.5,
                                    top + icon * 0.5, icon * 0.85, icon * 0.7, time, radius);
            if (group->count > 1) {
                canvas.save();
                canvas.translate(static_cast<float>(x + icon - 8.0 * kWaveUi),
                                 static_cast<float>(top + 7.0 * kWaveUi));
                canvas.rotate(static_cast<float>(20.0 * kPi / 180.0));
                TextStyle amount;
                amount.size = 8.0 * kWaveUi;
                amount.align = Align::Centre;
                text(canvas, "x" + std::to_string(group->count), 0.0, 0.0, amount);
                canvas.restore();
            }
        }
        x += columnStep;
    }

    // A dead flower's line, once the card has been dismissed. Nobody standing
    // closes the game, so a dead flower here always has a next wave coming.
    if (!net_.dead() || deathCardVisible_) return;
    TextStyle waiting;
    waiting.size = 10.0 * kWaveUi;
    waiting.align = Align::Centre;
    const std::string line = "You will respawn next wave";
    const double pillWidth = textWidth(canvas, line, waiting.size) + 12.0 * kWaveUi;
    const double pillHeight = 16.0 * kWaveUi;
    const double pillY = height * 0.5 + 50.0 * kWaveUi;
    setFill(canvas, kInk, 0.35);
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(middle - pillWidth * 0.5),
                     static_cast<float>(pillY - pillHeight * 0.5), static_cast<float>(pillWidth),
                     static_cast<float>(pillHeight), static_cast<float>(3.0 * kWaveUi));
    canvas.fill();
    text(canvas, line, middle, pillY, waiting);
}

// Render the flower face.
// Time O(1), space O(1).
void drawFlowerFace(Canvas& canvas, std::uint32_t colour, double radius, double eyeX, double eyeY,
                    double mouth); // app_hud.cpp

// Render the trial HUD.
// Time O(n^2), space O(bytes + pixels).
void App::drawTrialHud(Canvas& canvas, double time) {
    trialStartButton_ = Rect{};
    const NetClient::TrialView& trial = net_.trial();
    if (!isTrialRealm(net_.view().realm()) || !trial.known) return;
    const double middle = canvas.width() * 0.5;

    // The waves' gauge, in yellow, with no mob icons under it. In a timed
    // room the yellow fills up to the three-star time and the red, drawn
    // over it, fills up to the failure time, so both are running from the
    // first second and the room fails when the red is full. A defeat room
    // fills the yellow one step per mob killed, across all its waves.
    double y = 30.0 * kWaveUi;
    // Between rooms the server has already moved on to the next room's
    // count, so a cleared room just shows full.
    double fill = trial.phase != TrialPhase::Active ? 1.0
                  : trial.total > 0                 ? static_cast<double>(trial.killed) / trial.total
                                                    : 0.0;
    double red = 0.0;
    if (trial.challenge == TrialChallenge::Timed && trial.threeStar > 0.0 && trial.failure > 0.0) {
        fill = trial.elapsed / trial.threeStar;
        red = trial.elapsed / trial.failure;
    }
    y += drawWaveGauge(canvas, middle, y, fill, 0xFFFF00u, red,
                       "Floor " + std::to_string(trial.floor) + ", Room " +
                           std::to_string(trial.chamber)) +
         8.0 * kWaveUi;

    TextStyle line;
    line.align = Align::Left;
    line.size = 8.0 * kWaveUi;
    const double lineY = y + line.size * 0.5;
    const std::string stars = "  |  Stars: " + std::to_string(trial.stars) + "/9";
    if (trial.challenge == TrialChallenge::Defeat) {
        // Four lives as four flowers, one grayed out per death, each as tall
        // as the line's text so the row keeps its old height.
        const std::string lead = "Defeat all enemies - ";
        const double icon = line.size;
        const double gap = 2.0 * kWaveUi;
        const double iconsWidth = 4.0 * icon + 3.0 * gap;
        const double leadWidth = textWidth(canvas, lead, line.size);
        const double total = leadWidth + iconsWidth + textWidth(canvas, stars, line.size);
        double x = middle - total * 0.5;
        text(canvas, lead, x, lineY, line);
        x += leadWidth;
        const int lives = std::clamp(4 - trial.deaths, 0, 4);
        for (int i = 0; i < 4; ++i) {
            const double r = icon * 0.5;
            canvas.save();
            canvas.translate(static_cast<float>(x + r), static_cast<float>(lineY));
            drawFlowerFace(canvas, i < lives ? 0xFFE763u : 0x9A9A9Au, r, 2.0 * (r / 25.0), 0.0,
                           14.5 * (r / 25.0));
            canvas.restore();
            x += icon + gap;
        }
        text(canvas, stars, x - gap, lineY, line);
    } else {
        line.align = Align::Centre;
        text(canvas, "Timed clear" + stars, middle, lineY, line);
    }
    y += line.size + 4.0 * kWaveUi;
    const double buffY = y + line.size * 0.5;
    if (trial.buff == TrialBuffKind::ProjectileCritical) {
        // The crit blessing as the dice petal (it draws itself tilted) and its rate.
        const std::string rate = "1.5x/4s";
        const double die = line.size * 1.1;
        const double gap = 4.0 * kWaveUi;
        const double total = die + gap + textWidth(canvas, rate, line.size);
        const double left = middle - total * 0.5;
        sprites_.drawPetal(canvas, content().petalIndex("dice"), Rarity::Common, left + die * 0.5,
                           buffY, die, 0.0, time);
        line.align = Align::Left;
        text(canvas, rate, left + die + gap, buffY, line);
    } else {
        line.align = Align::Centre;
        text(canvas, trialBuffLabel(trial.buff), middle, buffY, line);
    }
    line.align = Align::Centre;
    y += line.size + 6.0 * kWaveUi;
    line.size = 10.0 * kWaveUi;
    if (trial.reviveRemaining > 0.0) {
        text(canvas,
             "Reviving in " + std::to_string(static_cast<int>(std::ceil(trial.reviveRemaining))) +
                 "...",
             middle, y + line.size * 0.5, line);
    } else if (trial.phase == TrialPhase::Intermission) {
        text(canvas, "Room cleared - next room incoming", middle, y + line.size * 0.5, line);
    } else if (trial.phase == TrialPhase::Preparing) {
        // Nothing spawns until the player says so: time to fix the loadout.
        const double width = 110.0 * kWaveUi;
        const double height = 24.0 * kWaveUi;
        trialStartButton_ = Rect{middle - width * 0.5, y, width, height};
        ButtonStyle style;
        style.fill = kContinue;
        style.textSize = 12.0 * kWaveUi;
        const Vec2 mouse{window_.mouseX(), window_.mouseY()};
        button(canvas, trialStartButton_, "Start Room " + std::to_string(trial.chamber),
               hit(trialStartButton_, mouse),
               window_.mouseDown(MouseButton::Left) && hit(trialStartButton_, mouse), style);
    }
}

// Render the death summary.
// Time O(bytes + T), space O(bytes + S) (expected).
void App::drawDeathCard(Canvas& canvas, double time) {
    // No scrim of its own. The death dim is a wash over the WORLD alone,
    // painted long before this -- see the call in frame() -- and the card is
    // one of the things that stays at full brightness over it.
    const DeathCard card = deathCardLayout(canvas.width(), canvas.height(), deathCardSlide_);
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};

    // Bold white with the ordinary 0.12-of-size outline. No hint line under
    // the buttons: Continue is a click, with no key behind it.
    TextStyle line;
    line.align = Align::Centre;
    line.size = kDeathDestroyedBySize;
    text(canvas, "You were destroyed by:", card.destroyedBy.x, card.destroyedBy.y, line);

    line.size = kDeathKillerSize;
    const std::string killer = net_.killerName().empty() ? "A mysterious entity" : net_.killerName();
    text(canvas, killer, card.killer.x, card.killer.y, line);

    // In the skin the body died in: the corpse's own, which is the one this
    // life wore, or the account's when the corpse is out of the stream.
    std::string skinId = net_.equippedSkinId();
    const auto body = net_.view().entities().find(net_.view().self().netId);
    if (body != net_.view().entities().end()) skinId = body->second.equippedSkinId;
    drawDeathFlower(canvas, renderer_, sprites_, net_.profile().loadout, skinId, card.flower, time);

    const bool pressing = window_.mouseDown(MouseButton::Left);
    const bool overContinue = hit(card.continueBox, mouse);
    ButtonStyle continueStyle;
    continueStyle.fill = kDeathContinueFill;
    continueStyle.outlineWidth = kDeathContinueRim;
    continueStyle.radius = kDeathContinueRadius;
    continueStyle.textSize = kDeathContinueTextSize;
    button(canvas, card.continueBox, "Continue", overContinue, overContinue && pressing, continueStyle);

    const bool overClose = hit(card.closeBox, mouse);
    ButtonStyle closeStyle;
    closeStyle.fill = kDeathCloseFill;
    closeStyle.outlineWidth = kDeathCloseRim;
    closeStyle.radius = kDeathCloseRadius;
    closeStyle.textSize = kDeathCloseTextSize;
    button(canvas, card.closeBox, "Close", overClose, overClose && pressing, closeStyle);
}

// Compare two loot entries for display.
// Time O(bytes), space O(1).
bool App::LootOrder::operator()(const BoostView::Stack& a, const BoostView::Stack& b) const {
    if (a.second != b.second) return rarityIndex(a.second) > rarityIndex(b.second);
    const auto& left = content().petal(a.first).name;
    const auto& right = content().petal(b.first).name;
    return left != right ? left < right : a.first < b.first;
}

// Apply the loot adjustments.
// Time O(items log items + items * log loot), space O(1).
void App::applyLootAdjustments() {
    auto& pending = net_.boost().pendingLoot;
    for (auto it = pending.begin(); it != pending.end();) {
        auto& [key, delta] = *it;
        if (delta > 0 && key.first < content().petalCount()) {
            auto& count = runLoot_[key];
            count += static_cast<std::uint32_t>(std::min<std::int64_t>(delta, UINT32_MAX - count));
        } else if (delta < 0) {
            const auto stack = key.first < content().petalCount() ? runLoot_.find(key) : runLoot_.end();
            if (stack != runLoot_.end()) {
                auto& count = stack->second;
                const auto taken = -std::max<std::int64_t>(delta, -static_cast<std::int64_t>(count));
                count -= static_cast<std::uint32_t>(taken);
                delta += taken;
                if (!count) runLoot_.erase(stack);
            }
            // A pickup can arrive a frame after its adjustment.
            if (delta < 0) {
                ++it;
                continue;
            }
        }
        it = pending.erase(it);
    }
}

// Tally the run loot.
// Time O(events * log items), space O(1).
void App::tallyRunLoot() {
    // While this client steers somebody else's flower, the self id is THAT
    // flower's, and what it picks up goes into its own player's bag.
    if (net_.controllingFlower()) return;
    const std::uint32_t self = net_.view().self().netId;
    if (self == 0) return;
    for (const ViewEvent& event : net_.view().events()) {
        // Somebody else's pickup is not the viewer's loot, and a drop pays out
        // one copy to each eligible flower -- so only the viewer's own cue
        // counts, and each one is exactly one item.
        if (event.kind != net::EventKind::PickedUp || event.otherNetId != self) continue;
        const auto petal = static_cast<std::uint16_t>(event.amount);
        if (petal >= content().petalCount()) continue;
        const Rarity rarity = clampRarity(static_cast<int>(event.flag));
        auto& count = runLoot_[{petal, rarity}];
        if (count < UINT32_MAX) ++count;
    }
}

namespace {

/// The "Collected this run" panel, measured off the same screenshot as the
/// card: a 4-wide grid of 50-unit tiles on a 60 pitch, 30 in from either side
/// of a panel black at 0.55, its corner where the minimap's is. A short last
/// row is centred, as the screenshot centres its two.
constexpr int kRunLootColumns = 4;
constexpr double kRunLootTile = 50.0;
constexpr double kRunLootPitch = 60.0;
constexpr double kRunLootSide = 30.0;
constexpr double kRunLootMargin = 10.0;
constexpr double kRunLootTitleY = 33.0; ///< middle of the title, from the panel top
constexpr double kRunLootTitleSize = 24.0;
constexpr double kRunLootGridY = 65.0; ///< top of the first row, from the panel top
constexpr double kRunLootBottom = 20.0;
constexpr double kRunLootRadius = 6.0;
constexpr double kRunLootShade = 0.55;
/// The panel stops growing before it reaches the loadout bar. Rows past that
/// are dropped from the end, which is the commonest tier.
constexpr double kRunLootFloor = 260.0;

} // namespace

// Render the loot collected this run.
// Time O(n^3 + T), space O(bytes + S).
void App::drawRunLoot(Canvas& canvas, double time) {
    if (runLoot_.empty()) return;

    const double width = kRunLootSide * 2.0 + kRunLootTile * kRunLootColumns +
                         (kRunLootPitch - kRunLootTile) * (kRunLootColumns - 1);
    const double left = canvas.width() - kRunLootMargin - width;
    const double top = kRunLootMargin;
    const int fitRows = std::max(1, static_cast<int>((canvas.height() - kRunLootFloor - top -
                                                      kRunLootGridY + (kRunLootPitch - kRunLootTile)) /
                                                     kRunLootPitch));
    const int wantRows = (static_cast<int>(runLoot_.size()) + kRunLootColumns - 1) / kRunLootColumns;
    const int rows = std::min(wantRows, fitRows);
    auto next = runLoot_.begin();
    const double height =
        kRunLootGridY + rows * kRunLootPitch - (kRunLootPitch - kRunLootTile) + kRunLootBottom;

    // Fades with the card's slide, so it leaves with it on Close.
    canvas.setGlobalAlpha(static_cast<float>(std::clamp(deathCardSlide_, 0.0, 1.0)));
    setFill(canvas, 0x000000u, kRunLootShade);
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(left), static_cast<float>(top), static_cast<float>(width),
                     static_cast<float>(height), static_cast<float>(kRunLootRadius));
    canvas.fill();

    TextStyle title;
    title.size = kRunLootTitleSize;
    title.align = Align::Centre;
    text(canvas, "Collected this run", left + width * 0.5, top + kRunLootTitleY, title);

    for (int row = 0; row < rows; ++row) {
        const int first = row * kRunLootColumns;
        const int inRow = std::min(kRunLootColumns, static_cast<int>(runLoot_.size()) - first);
        const double rowWidth = kRunLootTile * inRow + (kRunLootPitch - kRunLootTile) * (inRow - 1);
        const double rowLeft = left + (width - rowWidth) * 0.5;
        const double rowTop = top + kRunLootGridY + row * kRunLootPitch;
        for (int i = 0; i < inRow; ++i) {
            const auto& [stack, count] = *next++;
            ItemTile tile;
            tile.petalIndex = stack.first;
            tile.rarity = stack.second;
            if (count > 1) tile.badge = "x" + stackCountText(count);
            tile.timeSeconds = time;
            drawItemTile(canvas, sprites_,
                         Rect{rowLeft + i * kRunLootPitch, rowTop, kRunLootTile, kRunLootTile}, tile);
        }
    }
    canvas.setGlobalAlpha(1.0f);
}

// Render the disconnect banner.
// Time O(bytes + pixels), space O(bytes + pixels).
void App::drawDisconnectBanner(Canvas& canvas) {
    // A strip across the very top, with the world and the HUD still drawing
    // underneath it. A dropped socket does not take the game off the screen.
    setFill(canvas, 0xC81E1Eu, 0.85);
    canvas.fillRect(0, 0, static_cast<float>(canvas.width()), 38.0f);

    TextStyle style;
    style.size = 16;
    style.align = Align::Centre;
    style.strokeWidth = 0;
    // Only promises the redial when there is one: a socket that was hung up
    // on deliberately is not coming back by itself.
    text(canvas,
         net_.reconnecting() ? "Disconnected from server. Reconnecting..."
                             : "Disconnected from server.",
         canvas.width() * 0.5, 19.0, style);
}

// Check the connection lost.
// Time O(1), space O(1).
bool App::connectionLost() const {
    // Both halves of a redial: the wait between attempts reports Failed, an
    // attempt in flight reports Connecting. Testing only the first blinked
    // the banner out for the length of every try.
    return net_.status() == NetClient::Status::Failed || net_.reconnecting();
}

} // namespace flix
