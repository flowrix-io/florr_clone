// The title screen: where a logged-in player stands before there is a world.
//
// The scrolling backdrop and its drifting petals, the flower's name, the
// spawn picker's two rows, the Ready button and the daily-login card. The
// panels over it are the menu system's (client/ui/menus.h) and the chat line
// under it is app_chat.cpp's -- what is left here is the screen those are
// drawn on, plus the one decision it exists to take: where the next game
// starts.
//
// The picker is the part worth knowing about. Every staged map contributes
// the player spawn rectangles somebody drew on it; the default and the two
// realms with no map file of their own are synthesised at the front; and
// pickerTabs() files the result under one tab per biome -- so a build with
// one map shows the row the browser build has, and a build with seven still
// fits the frame.

#include "client/app.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <utility>

#include "client/app_internal.h"
#include "client/ease.h"
#include "client/render/art_cache.h"
#include "client/ui/draw.h"
#include "client/ui/face_metrics.h"
#include "client/ui/menu_style.h"
#include "client/ui/text_input.h"
#include "shared/game/prestige.h"
#include "shared/game/constants.h"

namespace flix {

using namespace flix::ui;

namespace {

/// The spawn picker's two rows. A row is sized so all of its buttons fit the
/// design width with a gap between them, shrinking from the natural width
/// when it has to and never growing past it.
constexpr double kPickerRowHeight = 32.0;
/// The picker's height when it is one row of tabs-as-buttons: the height
/// the original single biome row had.
constexpr double kPickerSingleRowHeight = 35.0;
constexpr double kPickerGap = 10.0;
/// A picker button's NATURAL width, and its widest: the browser build's biome
/// button, which is 90 by 35 however many biomes the row holds. The row only
/// ever shrinks from this. Letting a short row divide the frame between its
/// buttons instead made every one of them a 150-wide slab -- a picker that
/// looks like a different control depending on how many maps are staged, and
/// nothing like the row it replaced.
constexpr double kPickerNaturalWidth = 90.0;
/// The floor a crowded row shrinks to. Below it the labels stop fitting, so
/// the row is allowed to run off the frame instead -- which is what the
/// reference does, and better than an unreadable button.
constexpr double kPickerMinWidth = 70.0;
/// Breathing room the widest row keeps from the design frame's edges.
constexpr double kPickerMargin = 10.0;

/// The ink of the arrow inside it, and the wash laid over the title backdrop
/// while the arrow is up.
constexpr std::uint32_t kPrestigeArrowInk = 0x3A2F00u;
constexpr double kPrestigeBackdropWash = 0.14;

/// The backdrop's petals are drawn at 0.5x to 2x of this.
constexpr double kTitlePetalPixels = 32.0;

/// The XP gauge between the picker and the loadout bar: flooooio's title
/// Gauge, 200 by 25 (UITitle.ts). flooooio lays out in a 1300 by 650 frame
/// that fills the window by max() the way this client's design space does, so
/// at 1920 by 1080 its frame -- and the gauge -- stands 1080/650 times larger.
constexpr double kFlooooioScale = 1080.0 / 650.0;
constexpr double kTitleXpWidth = 200.0 * kFlooooioScale;
constexpr double kTitleXpHeight = 25.0 * kFlooooioScale;
/// The gap the gauge keeps from the picker above it and the loadout bar under
/// it. Where the two leave it too little room -- the classic bar hangs its key
/// caps above its first row -- it shrinks whole, down to this share of its
/// size, rather than sitting on either.
constexpr double kTitleXpClearance = 6.0;
constexpr double kTitleXpMinScale = 0.5;
/// The label does not shrink with it past the size the in-game XP bar's level
/// is written at, which already stands taller than the strip it labels.
constexpr double kTitleXpMinTextSize = 14.0;
/// GAUGE_XP_BACKGROUND_COLOR_CODE and xpGaugeSources' fill (Gauge.ts).
constexpr std::uint32_t kTitleXpTrack = 0x333333u;
constexpr std::uint32_t kTitleXpFill = 0xE4ED61u;
/// The fill's thickness and the label's size, as shares of the gauge's
/// height; the fraction under which the fill fades out instead of shrinking
/// to a bare dot of rounded cap; and how far the drawn fill closes on the real
/// one per 60th of a second -- all Gauge.ts's.
constexpr double kTitleXpFillThickness = 0.8;
constexpr double kTitleXpTextShare = 0.4;
constexpr double kTitleXpFadeBelow = 0.05;
const double kTitleXpEaseSeconds = easeTimeConstant(0.05);

/// How long the loading screen waits for the server to answer Ready before it
/// gives up and puts the lobby back. A join is answered within a tick; this
/// is for the one that went missing, so a player is never left looking at
/// "Loading..." with no way off it.
constexpr double kJoinTimeoutSeconds = 10.0;

struct TrialPickerLayout {
    Rect panel;
    Rect close;
    Rect route;
    Rect start;
    std::vector<Rect> floors;
    std::vector<Rect> claims;
};

TrialPickerLayout trialPickerLayout(double viewWidth, double viewHeight, bool refreshing) {
    TrialPickerLayout out;
    const double width = std::max(320.0, std::min(1120.0, viewWidth - 24.0));
    const bool narrow = viewWidth < 700.0;
    const double maxHeight = narrow ? 820.0 : 720.0;
    const double height = std::max(430.0, std::min(maxHeight, viewHeight - 24.0));
    out.panel = {viewWidth * 0.5 - width * 0.5, viewHeight * 0.5 - height * 0.5,
                 width, height};
    out.close = closeButtonRect(out.panel);
    out.route = {out.panel.x + 28.0, out.panel.y + 126.0,
                 refreshing ? 230.0 : out.panel.w - 56.0, 50.0};
    out.start = {out.panel.x + out.panel.w * 0.5 - 112.0,
                 out.panel.bottom() - 57.0, 224.0, 42.0};

    const int count = refreshing ? kTrialFloorCount - kTrialPermanentFloorCount
                                 : kTrialPermanentFloorCount;
    const int columns = refreshing ? (narrow ? 1 : 2) : (narrow ? 2 : 4);
    const int rows = (count + columns - 1) / columns;
    const double gap = narrow ? 8.0 : (refreshing ? 16.0 : 12.0);
    const double gridTop = out.panel.y + 210.0;
    const double gridBottom = out.panel.bottom() - 126.0;
    const double cellH = std::max(44.0, (gridBottom - gridTop - (rows - 1) * gap) / rows);
    const double cellW = (out.panel.w - 56.0 - (columns - 1) * gap) / columns;
    out.floors.reserve(static_cast<std::size_t>(count));
    out.claims.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        const Rect cell{out.panel.x + 28.0 + (i % columns) * (cellW + gap),
                        gridTop + (i / columns) * (cellH + gap), cellW, cellH};
        out.floors.push_back(cell);
        const double claimH = std::min(30.0, std::max(20.0, cellH * 0.36));
        out.claims.push_back({cell.x + 10.0, cell.bottom() - claimH - 8.0,
                              cell.w - 20.0, claimH});
    }
    return out;
}

/// The daily-login card's body; its border is the same colour at 0.7 value.
constexpr std::uint32_t kStreakPanel = 0x66FFFFu;
/// How long its star wobbles after a fresh claim.
constexpr double kStreakPulseSeconds = 3.0;

/// "17h 34m" / "4m 12s" / "9s", as the streak widget formats a countdown.
std::string formatDuration(std::int64_t millis) {
    if (millis <= 0) return "0s";
    const std::int64_t total = millis / 1000;
    const std::int64_t h = total / 3600;
    const std::int64_t m = (total % 3600) / 60;
    const std::int64_t sec = total % 60;
    if (h > 0) return std::to_string(h) + "h " + std::to_string(m) + "m";
    if (m > 0) return std::to_string(m) + "m " + std::to_string(sec) + "s";
    return std::to_string(sec) + "s";
}

/// A picker row's button width: the natural width, shrunk only as far as a
/// crowded row needs to fit `rowSpace`, and never below the floor that keeps
/// its labels readable. A row with room to spare gets buttons the size the
/// reference draws them, not the size of its share of the frame.
double pickerButtonWidth(std::size_t count, double rowSpace) {
    if (count == 0) return kPickerNaturalWidth;
    const double fitted = (rowSpace - kPickerMargin * 2.0 - (count - 1) * kPickerGap) /
                          static_cast<double>(count);
    return clamp(fitted, kPickerMinWidth, kPickerNaturalWidth);
}

/// One row of `count` buttons of `width` by `height`, centred on centreX at
/// `y`.
void layPickerRow(std::vector<Rect>& out, std::size_t count, double width, double centreX,
                  double y, double height = kPickerRowHeight) {
    if (count == 0) return;
    const double rowWidth = count * (width + kPickerGap) - kPickerGap;
    for (std::size_t i = 0; i < count; ++i) {
        out.push_back({centreX - rowWidth * 0.5 + i * (width + kPickerGap), y, width, height});
    }
}

/// How far through its level an XP total is, for the title gauge. Clamped,
/// unlike the in-game bar: here there is no plate for an over-full fill to
/// overhang.
double levelFraction(const LevelProgress& progress) {
    return progress.xpForNext > 0 ? clamp(progress.xpIntoLevel / progress.xpForNext, 0.0, 1.0)
                                  : 0.0;
}


} // namespace

void App::updateLobby() {
    // The XP gauge eases toward the profile rather than jumping to it: in from
    // empty the first time the screen shows, and on from where it stood when
    // a game comes back with more. Nothing moves until the profile is here --
    // every Profile carries the whole loadout, so an empty one is none yet.
    const Profile& profile = net_.profile();
    if (!profile.loadout.empty()) {
        const LevelProgress progress = levelFromTotalXp(profile.totalXp);
        if (progress.level != titleXpLevel_) {
            titleXpLevel_ = progress.level;
            titleXpShown_ = 0.0;
        }
        easeToward(titleXpShown_, levelFraction(progress), kTitleXpEaseSeconds);
    }

    // The join has been answered: into the world.
    if (net_.status() == NetClient::Status::Playing) {
        enterGame();
        return;
    }
    // Ready has gone out and the server has not answered it. The loading
    // screen stands in for the lobby until it does (see frame()), and nothing
    // on the lobby may be pressed through it: a second Ready would be a second
    // join, and a click on the picker would change where one already sent is
    // going.
    if (net_.joinPending()) {
        if (timeSeconds_ - joinStartedSeconds_ > kJoinTimeoutSeconds) {
            net_.cancelJoin();
            net_.addSystemMessage("The server did not answer. Press Ready to try again.");
        }
        return;
    }

    if (config_.autoTrialPickerPage != 0) {
        trialPickerOpen_ = true;
        trialRefreshingPicker_ = config_.autoTrialPickerPage == 2;
        selectedTrialFloor_ = trialRefreshingPicker_
                                  ? std::clamp(net_.trialProgress().unlockedFloor,
                                               kTrialPermanentFloorCount + 1, kTrialFloorCount)
                                  : std::clamp(net_.trialProgress().unlockedFloor,
                                               1, kTrialPermanentFloorCount);
        config_.autoTrialPickerPage = 0;
    } else if (config_.autoJoin && !config_.autoUsername.empty()) {
        startGame();
    }

    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    const LobbyLayout layout = lobbyLayout(window_.width(), window_.height());

    if (trialPickerOpen_) {
        updateTrialPicker();
        return;
    }

    // Exactly one thing owns the keyboard at a time. A panel's own search box
    // outranks the chat line, which outranks the name field, which outranks
    // the menu hotkeys -- otherwise typing a name opens half the menus.
    if (menus_.wantsText()) {
        // A panel is taking the keystrokes; nothing here may also read them.
    } else if (chatOpen_) {
        editChatLine();
    } else if (nameField_.focused) {
        editText(playerName_, 20, nameField_);
        ui::trackTextMouse(window_, nameField_, nameBox_,
                           ui::inputFieldRun(nameBox_, playerName_, nameField_), playerName_,
                           timeSeconds_);
        // Enter starts the game only from here, which is the one place the
        // reference accepts it: with nothing focused, Enter opens chat.
        if (window_.keyPressed(Key::Enter)) {
            nameField_.blur();
            startGame();
        } else if (window_.keyPressed(Key::Escape)) {
            nameField_.blur();
        }
    } else if (!menus_.handleKeys(window_)) {
        if (chatSlashPressed()) {
            openChatWithSlash();
        } else if (window_.keyPressed(Key::Enter) || pressedChatBox()) {
            chatOpen_ = true;
        }
    }
    // The transcript is on this screen too, and there is no zoom here for the
    // wheel to go to instead.
    scrollChat();

    // A release anywhere ends the press, including one a panel swallowed --
    // otherwise a button stays lit after a click that went somewhere else.
    if (window_.mouseReleased(MouseButton::Left)) pressedControl_.clear();

    // A click that landed on a panel or on the icon strip was for the menus,
    // and must not also start a game behind them.
    if (!menus_.capturesMouse(mouse)) {
        if (window_.mousePressed(MouseButton::Left)) {
            pressedControl_.clear();
            // Every title-screen control is hit inclusive on all four edges:
            // the browser wrote each test as `x >= left && x <= left + width`
            // (index.ts:877, 900, 915-916, 955-956), so its rightmost column
            // and bottom row are live where ui::hit -- half-open, because the
            // world's collision code needs it that way -- leaves them dead.
            if (insideInclusive(layout.ready, mouse)) pressedControl_ = "start";
            for (std::size_t i = 0; i < layout.tabs.size(); ++i) {
                if (insideInclusive(layout.tabs[i], mouse)) {
                    pressedControl_ = "tab_" + std::to_string(i);
                }
            }
            for (std::size_t i = 0; i < layout.doors.size(); ++i) {
                if (insideInclusive(layout.doors[i], mouse)) {
                    pressedControl_ = "door_" + std::to_string(i);
                }
            }
            if (insideInclusive(layout.prestige, mouse)) pressedControl_ = "prestige";
            if (insideInclusive(layout.trials, mouse)) pressedControl_ = "trials";
            for (const ShortcutChip& chip : shortcutChips(window_.width(), window_.height())) {
                if (!chip.id.empty() && insideInclusive(chip.box, mouse)) {
                    pressedControl_ = "chip_" + chip.id;
                }
            }
        }
        if (window_.mouseReleased(MouseButton::Left)) {
            const auto choose = [&](std::size_t choice) {
                if (spawnChoices_[choice].id == kTrialsSpawnChoice) return;
                menus_.settings().spawnChoice = spawnChoices_[choice].id;
            };
            bool onPicker = false;
            const std::vector<PickerTab> tabs = pickerTabs();
            for (std::size_t i = 0; i < layout.tabs.size() && i < tabs.size(); ++i) {
                if (!insideInclusive(layout.tabs[i], mouse)) continue;
                onPicker = true;
                pickerTab_ = tabs[i].id;
                // A tab with one door IS that door -- the arena, the
                // maze, a biome with a single entrance -- so one click picks
                // it rather than opening a row of one to click again.
                if (tabs[i].choices.size() == 1) choose(tabs[i].choices.front());
            }
            const PickerTab* open = nullptr;
            for (const PickerTab& tab : tabs) {
                if (tab.id == pickerTab_) open = &tab;
            }
            for (std::size_t i = 0; i < layout.doors.size(); ++i) {
                if (!insideInclusive(layout.doors[i], mouse)) continue;
                onPicker = true;
                if (open != nullptr && i < open->choices.size()) choose(open->choices[i]);
            }
            if (insideInclusive(layout.trials, mouse)) {
                onPicker = true;
                trialPickerOpen_ = true;
                trialRefreshingPicker_ = false;
                selectedTrialFloor_ = std::clamp(net_.trialProgress().unlockedFloor, 1,
                                                 kTrialPermanentFloorCount);
            }
            if (insideInclusive(layout.prestige, mouse)) {
                onPicker = true;
                ClientSettings& settings = menus_.settings();
                settings.prestige = !settings.prestige;
                // The arena and the maze have no prestige version, and their
                // tabs go while the arrow is up -- so a choice of either falls
                // back to the default rather than staying selected behind a
                // tab that is not there.
                if (settings.prestige && (settings.spawnChoice == kArenaSpawnChoice ||
                                          settings.spawnChoice == kMazeSpawnChoice)) {
                    settings.spawnChoice = defaultSpawnChoice();
                }
                pickerTab_ = pickerTabOf(settings.spawnChoice);
            }

            // Focus follows the click. Ready and the picker's two rows are the
            // things the reference lets you click WITHOUT losing the caret in
            // the name field; everything else blurs it.
            // Taking the name whole: a click into the box that was not already
            // focused selects it, so the first keystroke replaces the old name
            // rather than appending to it -- which is what a browser does and
            // what this box, capped at twenty characters, wants.
            if (insideInclusive(layout.name, mouse)) {
                if (!nameField_.focused) nameField_.focus(playerName_, timeSeconds_);
            } else if (!onPicker && !insideInclusive(layout.ready, mouse)) {
                nameField_.blur();
            }
            // A press on the slot opens the line and one elsewhere closes it
            // -- except on the transcript above it, where selecting a message
            // is done with the box open, as in the game.
            if (hit(titleChatBox(window_.width(), window_.height()), mouse)) {
                chatOpen_ = true;
            } else if (!chatRegion_.contains(mouse)) {
                chatOpen_ = false;
            }

            // A chip of the controls dock does what its key does. After the
            // chat line's own open/close above, or "Chat" would close itself.
            for (const ShortcutChip& chip : shortcutChips(window_.width(), window_.height())) {
                if (chip.id.empty() || !insideInclusive(chip.box, mouse) ||
                    pressedControl_ != "chip_" + chip.id) {
                    continue;
                }
                if (chip.id == "inventory") menus_.toggle(MenuId::Inventory);
                else if (chip.id == "crafting") menus_.toggle(MenuId::Crafting);
                else if (chip.id == "skills") menus_.toggle(MenuId::Talents);
                else if (chip.id == "mouse") {
                    menus_.settings().useMouseControls = !menus_.settings().useMouseControls;
                } else if (chip.id == "chat") chatOpen_ = true;
                break;
            }

            if (insideInclusive(layout.ready, mouse)) startGame();
        }
    }
}

void App::enterGame() {
    net_.view().snapAll();
    // The join's spawn point: the first snapshot has not placed the body
    // yet, and the view's own self position is still zero.
    camera_.snapTo(net_.selfPlaced() ? net_.view().selfDrawnPosition() : net_.arrival());
    // The live title screen (backdrop and Loading...) stays over the world
    // until the body arrives -- see wipeReadyToReveal() -- then the hole opens.
    beginSceneWipe(true);
    // --dead is the only route a scripted run has to the death card: being
    // killed for real is not something `--frames` can arrange.
    screen_ = config_.autoDead ? Screen::Dead : Screen::Playing;
    deathCardVisible_ = true;
    runLoot_.clear();
    // The browser starts the tutorial a second after the game's socket
    // authenticates, which is this moment: Game builds the Tutorial, and
    // reaching the world is what a Game exists for.
    //
    // A scripted login is not a player, and the card would cover a quarter
    // of every other capture -- which is precisely why the TypeScript
    // client's parity harness wrote `tutorial_completed` before those joins
    // and cleared it for the one shot that wanted the card. --tutorial is
    // that shot.
    if (config_.autoTutorial || config_.autoUsername.empty()) {
        tutorial_.beginGame(menus_.settings(), timeSeconds_, config_.autoTutorial);
    }
}

void App::startGame() {
    // One join in flight at a time. Ready cannot be pressed through the
    // loading screen, but Enter in the name field and the scripted join --
    // which asks again every frame until it is in -- both come through here.
    if (net_.joinPending()) return;
    // A scripted --spawn overrides the picker for this join only. It is
    // deliberately NOT written back to the settings: the file is the player's,
    // and a screenshot run that left "maze" in it would send their next
    // ordinary game to the maze.
    const std::string chosenTrial = trialStartFloor_ > 0
                                        ? std::string(kTrialsSpawnChoice) + ":" +
                                              std::to_string(trialStartFloor_)
                                        : std::string();
    const std::string where = !chosenTrial.empty()
                                  ? chosenTrial
                                  : (config_.autoSpawn.empty() ? menus_.settings().spawnChoice
                                                               : config_.autoSpawn);
    const bool prestige = config_.autoPrestige || (config_.autoSpawn.empty() && prestigeOn());
    net_.joinGame(window_.width(), window_.height(), where, playerName_, prestige);
    trialStartFloor_ = 0;
    joinStartedSeconds_ = timeSeconds_;
    // The lobby is about to give way to the loading screen, which has no
    // field: a caret left in the name box would keep a phone's keyboard up
    // over it (publishKeyboardRegions).
    nameField_.blur();
}

void App::drawLoading(Canvas& canvas, double time) {
    // The connecting screen's layout -- the title and one static line under
    // it -- over the live backdrop. Drawn every frame the join is out, so the
    // page keeps moving while the server answers; the scene wipe then holds a
    // still of it while the world builds underneath.
    drawTitleStatus(canvas, "Loading...");
    (void)time;
}

// ---------------------------------------------------------------------------
// The backdrop
// ---------------------------------------------------------------------------

const SvgDocument* App::titleBackground(const std::string& backdrop) {
    // The ground artworks, by the name a spawn point's `backdrop` names them
    // with -- which defaults to the spawn point's own id, so a point called
    // `desert` gets the desert without saying anything. Anything unrecognised
    // tiles the garden's, which is what the browser build did too.
    static const std::unordered_map<std::string, std::string> kFiles = {
        {"default", "land.svg"},     {"garden", "land.svg"},
        {"desert", "desert.svg"},
        {"ocean", "ocean.svg"},   {"hel", "hel.svg"},       {"ant_hell", "ant_hell.svg"},
        {"sewers", "sewers.svg"}, {"jungle", "jungle.svg"}, {"computer", "computer.svg"},
        {"unknown", "unknown.svg"},
        // The generated Infinite world's rainbow (maps/ground/infinite.svg).
        {"infinite", "infinite.svg"},
        // The pyramid has no ground artwork of its own: its backdrop is its
        // floor tile, which is staged beside these. (A `pyramid.svg` here
        // would collide with the tile of that name -- everything stages flat.)
        {"pyramid", "pyramid_floor_c_0.svg"},
    };
    const auto entry = kFiles.find(backdrop);
    const std::string file = entry == kFiles.end() ? "land.svg" : entry->second;

    // Compiled on first use and kept: a player flicking along the picker would
    // otherwise re-parse an SVG per frame.
    auto cached = titleBackgrounds_.find(file);
    if (cached == titleBackgrounds_.end()) {
        auto document = std::make_shared<SvgDocument>(
            SvgDocument::fromFile(config_.dataDir + "/" + file));
        cached = titleBackgrounds_.emplace(file, std::move(document)).first;
    }
    // A missing or unparseable backdrop is optional art, never a failure: the
    // painted fallback below still reads as ground.
    return cached->second->empty() ? nullptr : cached->second.get();
}

void App::drawTitleBackground(Canvas& canvas, double time) {
    // The chosen door's own artwork, so the title screen shows the ground the
    // player is about to be dropped onto. A door that names no backdrop
    // shows its biome's, which is what the tab it sits under is called.
    std::string backdrop = "default";
    for (const SpawnChoice& choice : spawnChoices_) {
        if (choice.id != menus_.settings().spawnChoice) continue;
        if (!choice.backdrop.empty()) backdrop = choice.backdrop;
        else if (!choice.biome.empty()) backdrop = choice.biome;
        break;
    }
    const SvgDocument* texture = titleBackground(backdrop);

    // A fixed step per rendered frame rather than elapsed seconds: this is the
    // reference's own clock, and matching it is what keeps the two scrolling
    // at the same rate for the same number of frames.
    titleBackgroundTime_ += 16.0;

    if (texture) {
        // The camera runs a 2000px circle about the screen centre, so the
        // drift sweeps a full turn every five and a half minutes instead of
        // sliding down one diagonal forever. Speed is constant at r*omega.
        const double a = titleBackgroundTime_ * 0.00002;
        const double cameraX = canvas.width() * 0.5 + std::cos(a) * 2000.0;
        const double cameraY = canvas.height() * 0.5 + std::sin(a) * 2000.0;

        const double tileW = texture->width() > 0 ? texture->width() : 400.0;
        const double tileH = texture->height() > 0 ? texture->height() : 400.0;
        const double startX = std::floor(cameraX / tileW) * tileW;
        const double startY = std::floor(cameraY / tileH) * tileH;
        const int tilesX = static_cast<int>(std::ceil(canvas.width() / tileW)) + 2;
        const int tilesY = static_cast<int>(std::ceil(canvas.height() / tileH)) + 2;

        for (int i = 0; i <= tilesX; ++i) {
            for (int j = 0; j <= tilesY; ++j) {
                // Each tile is drawn two pixels oversized with the overlap
                // centred, and snapped to a whole pixel: a fractional origin
                // makes the seams crawl as the camera moves.
                const double x = std::floor(startX + i * tileW - cameraX - 1.0);
                const double y = std::floor(startY + j * tileH - cameraY - 1.0);
                // The counts above are the reference's, and they overshoot the
                // window by a tile in each direction; a tile that lands wholly
                // outside it is a whole SVG rasterized into nothing. On a
                // 1280x720 window that is twenty of the thirty-five.
                if (x + tileW + 2 <= 0 || y + tileH + 2 <= 0 ||
                    x >= canvas.width() || y >= canvas.height()) {
                    continue;
                }
                // Fifteen copies of one static picture a frame: on the web
                // that is a texture blit, everywhere else it is the artwork
                // (see art_cache.h for why those are not the same answer).
                if (!drawCachedArt(canvas, *texture, x, y, tileW + 2, tileH + 2)) {
                    texture->renderFitted(canvas, static_cast<float>(x), static_cast<float>(y),
                                          static_cast<float>(tileW + 2),
                                          static_cast<float>(tileH + 2),
                                          static_cast<float>(time));
                }
            }
        }
    } else {
        // No art: a flat field, which is what the reference falls back to. A
        // pattern here would be a second design nobody asked for.
        setFill(canvas, kBackdrop);
        canvas.fillRect(0, 0, static_cast<float>(canvas.width()),
                        static_cast<float>(canvas.height()));
    }

    // A golden wash while the arrow is up, so the screen says which world
    // Ready leads to before anyone reads the label.
    if (prestigeOn()) {
        canvas.save();
        canvas.setGlobalAlpha(static_cast<float>(kPrestigeBackdropWash));
        setFill(canvas, kPrestigeYellow);
        canvas.fillRect(0, 0, static_cast<float>(canvas.width()),
                        static_cast<float>(canvas.height()));
        canvas.restore();
    }

    drawTitlePetals(canvas, time);
}

void App::drawTitlePetals(Canvas& canvas, double time) {
    if (titlePetalTypes_.empty()) return;

    // A 2% chance per frame with no cap, which settles at about twenty petals
    // on a 1280-wide screen. The population is meant to build up, so a screen
    // opened a second ago is legitimately emptier than one left running.
    if (titleRng_.chance(0.02)) {
        TitlePetal petal;
        petal.x = -50.0;
        petal.y = titleRng_.unit() * canvas.height();
        petal.speedX = 0.5 + titleRng_.unit() * 2.0;
        petal.size = (0.5 + titleRng_.unit() * 1.5) * kTitlePetalPixels;
        petal.rotation = titleRng_.unit() * 360.0;
        petal.rotationSpeed = (titleRng_.unit() - 0.5) * 4.0;
        petal.petal = titlePetalTypes_[titleRng_.below(
            static_cast<std::uint32_t>(titlePetalTypes_.size()))];
        titlePetals_.push_back(petal);
    }

    // Purely horizontal: a petal's y is set once and never touched again, so
    // nothing bobs and nothing wraps. The only way off screen is the right.
    const double exit = canvas.width() + 50.0;
    for (TitlePetal& petal : titlePetals_) {
        petal.x += petal.speedX;
        petal.rotation += petal.rotationSpeed;
    }
    titlePetals_.erase(std::remove_if(titlePetals_.begin(), titlePetals_.end(),
                                      [exit](const TitlePetal& p) { return p.x > exit; }),
                       titlePetals_.end());

    // Animated petal art is baked at ~24fps in the reference, so quantise the
    // clock the SVG animations read rather than letting them run smooth.
    const double artTime = std::floor(time * 1000.0 / 42.0) * 0.042;
    // Oldest first: a new petal lands on top of the ones already flying.
    for (const TitlePetal& petal : titlePetals_) {
        sprites_.drawPetal(canvas, petal.petal, Rarity::Common, petal.x + petal.size * 0.5,
                           petal.y + petal.size * 0.5, petal.size,
                           petal.rotation * kPi / 180.0, artTime);
    }
}

// ---------------------------------------------------------------------------
// Layout and drawing
// ---------------------------------------------------------------------------

std::vector<App::PickerTab> App::pickerTabs() const {
    // Every biome the doors are filed under, in the order the doors were
    // loaded -- which is the order maps.json lists the maps, so the
    // overworld's own doors decide the row and a temporary map never
    // reorders it -- and the maze last.
    std::vector<PickerTab> tabs;
    PickerTab maze{kMazeSpawnChoice, "Maze", 0x573D80u, {}};
    for (std::size_t i = 0; i < spawnChoices_.size(); ++i) {
        const SpawnChoice& choice = spawnChoices_[i];
        if (choice.id == kAdminArenaSpawnChoice && !net_.isSkinAdmin()) continue;
        if (choice.id == kMazeSpawnChoice) {
            maze.color = choice.color;
            maze.choices.push_back(i);
            continue;
        }
        // The Trial Grounds are the trophy button at the row's right end,
        // not a tab.
        if (choice.id == kTrialsSpawnChoice) continue;
        // A door with no biome at all files under its own id, so it is still
        // reachable rather than silently dropped from the picker.
        const std::string& biome = choice.biome.empty() ? choice.id : choice.biome;
        PickerTab* tab = nullptr;
        for (PickerTab& candidate : tabs) {
            if (candidate.id == biome) tab = &candidate;
        }
        if (tab == nullptr) {
            // The tab wears the colour of its first door, which for the
            // overworld's doors is the colour the biome always had.
            tabs.push_back(PickerTab{biome, titleCaseId(biome), choice.color, {}});
            tab = &tabs.back();
        }
        tab->choices.push_back(i);
    }
    // The maze wears the colour of the biome it is today, as that biome's own
    // tab does; the purple stays for a biome with no tab of its own.
    const char* mazeBiome =
        kMazeBiomeGroups[static_cast<std::size_t>(activeMaze().biome())];
    for (const PickerTab& tab : tabs) {
        if (tab.id == mazeBiome) maze.color = tab.color;
    }
    // The maze has no prestige version.
    if (!prestigeOn()) {
        tabs.push_back(std::move(maze));
    }
    return tabs;
}

bool App::prestigeOn() const {
    return menus_.settings().prestige && net_.profile().skills.prestigeUnlocked();
}

std::string App::pickerTabOf(const std::string& choiceId) const {
    const std::vector<PickerTab> tabs = pickerTabs();
    for (const PickerTab& tab : tabs) {
        for (std::size_t i : tab.choices) {
            if (spawnChoices_[i].id == choiceId) return tab.id;
        }
    }
    return tabs.empty() ? std::string() : tabs.front().id;
}

std::string App::defaultSpawnChoice() const {
    // There is no Default button any more: no choice means the first tab's
    // first door, so the picker always has something lit.
    for (const PickerTab& tab : pickerTabs()) {
        if (!tab.choices.empty()) return spawnChoices_[tab.choices.front()].id;
    }
    return {};
}

App::LobbyLayout App::lobbyLayout(int viewWidth, int viewHeight) const {
    // The browser title screen's rhythm, measured from the centre: the name
    // field and the Ready button side by side a hundred above it, the
    // "Spawn At:" label halfway between that and the tabs, then the picker's two rows -- the biome
    // tabs at twenty-two above and the selected biome's doors at fourteen
    // below -- both of which have to clear the loadout bar at fifty below.
    const double centreX = viewWidth * 0.5;
    const double centreY = viewHeight * 0.5;

    LobbyLayout layout;
    layout.name = {centreX - 200.0, centreY - 100.0, 280.0, 42.0};
    layout.ready = {centreX + 120.0, centreY - 100.0, 120.0, 42.0};

    // Each row is sized to fit the frame on its own, so neither wraps:
    // wrapping would put the picker on top of the loadout bar. The frame is
    // the design width, or less of it when the window's aspect shows less --
    // a 16:9 window scaled to the design HEIGHT shows about 1650 units.
    const double rowSpace = std::min(static_cast<double>(viewWidth),
                                     static_cast<double>(kDesignWidth));
    const std::vector<PickerTab> tabs = pickerTabs();
    // One row when every tab has at most one door -- the shipped case, where
    // a biome is entered from its main area alone and the sublevels hang off
    // pads. The tabs are then the buttons themselves, in the slot the
    // picker's original single row had (twenty above centre, thirty-five
    // tall), and there is no doors row to open. Two rows only when some tab
    // really has several doors to choose between.
    bool singleRow = true;
    for (const PickerTab& tab : tabs) singleRow &= tab.choices.size() <= 1;
    if (singleRow) {
        layPickerRow(layout.tabs, tabs.size(), pickerButtonWidth(tabs.size(), rowSpace), centreX,
                     centreY - 20.0, kPickerSingleRowHeight);
    } else {
        layPickerRow(layout.tabs, tabs.size(), pickerButtonWidth(tabs.size(), rowSpace), centreX,
                     centreY - 22.0);
        for (const PickerTab& tab : tabs) {
            if (tab.id != pickerTab_) continue;
            layPickerRow(layout.doors, tab.choices.size(),
                         pickerButtonWidth(tab.choices.size(), rowSpace), centreX,
                         centreY + 14.0);
        }
    }

    // The Prestige arrow: square, the tab row's height, a gap left of its
    // first tab, so it reads as a switch on the whole row rather than as one
    // more biome. Only there once the talent is bought: left empty, it is
    // neither drawn nor hit.
    if (!layout.tabs.empty() && net_.profile().skills.prestigeUnlocked()) {
        const Rect& first = layout.tabs.front();
        layout.prestige = {first.x - kPickerGap - first.h, first.y, first.h, first.h};
    }
    // The Trial Grounds trophy mirrors it at the row's other end: the same
    // square, a gap right of the last tab. Like the maze it has no prestige
    // version, so it goes while the arrow is up.
    if (!layout.tabs.empty() && net_.trialProgress().discovered && !prestigeOn()) {
        const Rect& last = layout.tabs.back();
        layout.trials = {last.right() + kPickerGap, last.y, last.h, last.h};
    }

    // The XP gauge takes the middle of whatever the picker leaves above the
    // loadout bar -- flooooio's own slot for it, over its inventory -- at its
    // full size wherever that fits, which is every shape but the classic bar.
    double pickerBottom = centreY;
    for (const Rect& r : layout.tabs) pickerBottom = std::max(pickerBottom, r.bottom());
    for (const Rect& r : layout.doors) pickerBottom = std::max(pickerBottom, r.bottom());
    const double loadoutTop = centreY + titleLoadoutTopY(menus_.settings().classicLoadoutBar);
    const double room = loadoutTop - pickerBottom - kTitleXpClearance * 2.0;
    const double scale = clamp(room / kTitleXpHeight, kTitleXpMinScale, 1.0);
    const double xpW = kTitleXpWidth * scale;
    const double xpH = kTitleXpHeight * scale;
    layout.xp = {centreX - xpW * 0.5, (pickerBottom + loadoutTop - xpH) * 0.5, xpW, xpH};
    return layout;
}

void App::drawLobby(Canvas& canvas, double time) {
    const double centreX = canvas.width() * 0.5;
    const double centreY = canvas.height() * 0.5;
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    // A panel under the pointer owns it: the reference stops updating the
    // title screen's hover as soon as one of its menus is open, so a button
    // does not light up through the card standing on it. A pointer that has
    // left the window owns nothing at all -- `mouseleave` drops the hovered
    // biome, the hovered Ready button and the latched press together.
    const bool freeMouse = pointerInWindow(window_) && !menus_.capturesMouse(mouse);

    drawTitleLogo(canvas, centreX, centreY - 205.0, true);

    const LobbyLayout layout = lobbyLayout(canvas.width(), canvas.height());

    nameBox_ = layout.name;
    // The raw value while it is being edited, so the caret and the highlight
    // land on the glyphs actually drawn; the ellipsised form once the caret
    // has gone, which is what keeps a long name inside its box. Measured at
    // the size the field draws in, because a narrower measure would cut too
    // much.
    const double nameSpan = inputFieldBand(layout.name).w - kInputPadding * 2;
    inputField(canvas, layout.name,
               nameField_.focused
                   ? playerName_
                   : ellipsize(playerName_, inputTextSize(layout.name), nameSpan),
               "This flower is called...", nameField_.focused, time, &nameField_);

    ButtonStyle readyStyle;
    readyStyle.fill = 0x1DD129u;
    readyStyle.textSize = 18.0;
    button(canvas, layout.ready, "Ready", freeMouse && insideInclusive(layout.ready, mouse),
           freeMouse && pressedControl_ == "start", readyStyle);

    TextStyle label;
    label.size = 18.0;
    label.align = Align::Centre;
    // Centred in the gap between the name field and the biome tabs, so it
    // belongs to neither.
    const double labelY = layout.tabs.empty()
                              ? centreY - 50.0
                              : (layout.name.bottom() + layout.tabs.front().y) * 0.5;
    if (prestigeOn()) {
        label.fill = kPrestigeYellow;
        text(canvas, std::string("Spawn At (") + kPrestigeLabel + "):", centreX, labelY, label);
    } else {
        text(canvas, "Spawn At:", centreX, labelY, label);
    }

    // The picker: a row of biome tabs, and under it the doors of the open
    // tab. The chosen one in each row is drawn darker with a heavier
    // outline, rather than brighter: hover already means brighter, and two
    // states that both brighten are two states nobody can tell apart.
    const auto pickerButton = [&](const Rect& box, const std::string& text_,
                                  std::uint32_t colour, bool chosen, const std::string& id) {
        ButtonStyle style;
        style.fill = chosen ? hsvScale(colour, 0.85) : colour;
        style.outlineWidth = chosen ? 5.0 : 4.0;
        // A crowded row shrinks its type with its buttons, so "Ant Hell"
        // still fits inside one. A row at its natural width keeps the
        // reference's 14.
        style.textSize = box.w < kPickerNaturalWidth ? 12.0 : 14.0;
        button(canvas, box, text_, freeMouse && !chosen && insideInclusive(box, mouse),
               freeMouse && pressedControl_ == id, style);
    };
    const std::vector<PickerTab> tabs = pickerTabs();
    const PickerTab* open = nullptr;
    for (std::size_t i = 0; i < layout.tabs.size() && i < tabs.size(); ++i) {
        const bool chosen = tabs[i].id == pickerTab_;
        if (chosen) open = &tabs[i];
        pickerButton(layout.tabs[i], tabs[i].label, tabs[i].color, chosen,
                     "tab_" + std::to_string(i));
    }
    for (std::size_t i = 0; open != nullptr && i < layout.doors.size() &&
                            i < open->choices.size(); ++i) {
        const SpawnChoice& choice = spawnChoices_[open->choices[i]];
        const bool chosen = choice.id == menus_.settings().spawnChoice;
        // The maze's one door is its tab's colour: today's biome.
        pickerButton(layout.doors[i], choice.label,
                     choice.id == kMazeSpawnChoice ? open->color : choice.color, chosen,
                     "door_" + std::to_string(i));
    }

    drawPrestigeButton(canvas, layout.prestige,
                       freeMouse && insideInclusive(layout.prestige, mouse),
                       freeMouse && pressedControl_ == "prestige");
    drawTrialsButton(canvas, layout.trials, freeMouse && insideInclusive(layout.trials, mouse),
                     freeMouse && pressedControl_ == "trials");

    // Not until the profile is here, or a returning player's first frame reads
    // "Lvl 1".
    if (!net_.profile().loadout.empty()) drawTitleXpBar(canvas, layout.xp);

    drawShortcutDock(canvas, freeMouse, mouse);

    drawTitleChat(canvas, time);
    if (statsVisible()) drawStatsCounters(canvas, true);
}

// ---------------------------------------------------------------------------
// The wordmark and the controls dock
// ---------------------------------------------------------------------------

void App::drawTitleLogo(Canvas& canvas, double centreX, double y, bool tagline) {
    constexpr double kWordSize = 64.0;
    constexpr double kTagGap = 10.0;
    constexpr double kPillWidth = 54.0;
    constexpr double kPillHeight = 22.0;

    // "flowrix" with a BETA tag hung off its top-right, the pair centred as
    // one: the tag is part of the mark, not a second word.
    const double word = textWidth(canvas, "flowrix", kWordSize);
    const double left = centreX - (word + kTagGap + kPillWidth) * 0.5;
    TextStyle mark;
    mark.size = kWordSize;
    mark.align = Align::Left;
    // Round joins: at this size the default miters spike off the l, i and r.
    mark.roundJoin = true;
    text(canvas, "flowrix", left, y, mark);

    const Rect pill{left + word + kTagGap, y - 28.0, kPillWidth, kPillHeight};
    plate(canvas, pill, kWarning, 6.0, borderOf(kWarning), 3.0);
    TextStyle beta;
    beta.size = 12.0;
    beta.align = Align::Centre;
    beta.fill = 0x3A2F00u;
    beta.strokeWidth = 0;
    text(canvas, "BETA", pill.x + pill.w * 0.5, pill.y + pill.h * 0.5 + 1.0, beta);

    if (!tagline) return;
    TextStyle line;
    line.size = 16.0;
    line.align = Align::Centre;
    text(canvas, "Gather petals. Battle mobs. Grow your flower.", centreX, y + 46.0, line);
}

namespace {

constexpr double kChipHeight = 30.0;
constexpr double kChipGap = 8.0;
constexpr double kChipTextSize = 13.0;
constexpr double kCapHeight = 22.0;
constexpr double kCapMinWidth = 26.0;
constexpr double kCapPadding = 14.0;
constexpr double kChipInset = 5.0;

double chipTextWidth(const std::string& s) {
    return ui::face_metrics::measure(s, static_cast<float>(kChipTextSize));
}

} // namespace

std::vector<App::ShortcutChip> App::shortcutChips(int viewWidth, int viewHeight) const {
    const ClientSettings& settings = menus_.settings();
    // keyName is the icon strip's caption and knows only the keys that strip
    // can be bound to; the dock also prints Shift, Ctrl, Alt and the arrows.
    const auto key = [&](ControlAction action) -> std::string {
        const Key bound = settings.controlKey(action);
        switch (bound) {
            case Key::LeftShift: case Key::RightShift: return "Shift";
            case Key::LeftCtrl: case Key::RightCtrl: return "Ctrl";
            case Key::LeftAlt: case Key::RightAlt: return "Alt";
            case Key::Up: return "Up";
            case Key::Down: return "Down";
            case Key::Left: return "Left";
            case Key::Right: return "Right";
            case Key::Delete: return "Del";
            case Key::Unknown: return {};
            default: return keyName(bound);
        }
    };

    // The keys are the player's own bindings, so a rebound Inventory reads as
    // what it now is. Movement shows as one cap when all four are single
    // letters (WASD) and as a generic one when they are not.
    std::string moveCap = key(ControlAction::MoveUp) + key(ControlAction::MoveLeft) +
                          key(ControlAction::MoveDown) + key(ControlAction::MoveRight);
    if (moveCap.size() != 4) moveCap = "WASD";

    std::vector<ShortcutChip> chips;
    const auto add = [&](std::string id, std::string cap, std::string label) {
        // An action with no key has nothing to show on a cap.
        if (cap.empty()) return;
        ShortcutChip chip;
        chip.id = std::move(id);
        chip.cap = std::move(cap);
        chip.label = std::move(label);
        chips.push_back(std::move(chip));
    };
    add("", moveCap, "Move (or arrow keys)");
    add("", key(ControlAction::ExtendPetals), "Extend petals");
    add("", key(ControlAction::RetractPetals), "Retract petals");
    add("inventory", key(ControlAction::Inventory), "Inventory");
    add("crafting", key(ControlAction::Crafting), "Craft");
    add("skills", key(ControlAction::Skills), "Talents");
    add("", "Click", "Use a loadout item");
    add("", "1-9", "Swap with secondary loadout");
    add("", key(ControlAction::SwapLoadoutRows), "Swap loadout rows");
    add("mouse", key(ControlAction::ToggleMouseControls),
        settings.useMouseControls ? "Mouse controls" : "Keyboard controls");
    add("chat", key(ControlAction::Chat), "Chat");
    // Q, E and T arm and empty the trash slot, which only the classic bar
    // has; the modern one leaves them unbound and must not advertise them.
    if (settings.classicLoadoutBar) {
        add("", "Q  E", "Swap petals");
        add("", "T", "Unequip petal");
    }

    for (ShortcutChip& chip : chips) {
        const double capW = std::max(kCapMinWidth, chipTextWidth(chip.cap) + kCapPadding);
        chip.box.w = kChipInset + capW + 8.0 + chipTextWidth(chip.label) + 14.0;
        chip.box.h = kChipHeight;
    }

    // Greedy rows, each centred, wrapped at the narrower of the frame and a
    // width that keeps the dock a compact block under the loadout bar.
    const double maxRow = std::min(static_cast<double>(viewWidth) - 40.0, 800.0);
    std::size_t first = 0;
    double y = viewHeight * 0.5 +
               titleHintsOffsetY(settings.classicLoadoutBar) + 22.0;
    while (first < chips.size()) {
        std::size_t last = first;
        double rowW = chips[first].box.w;
        while (last + 1 < chips.size() && rowW + kChipGap + chips[last + 1].box.w <= maxRow) {
            ++last;
            rowW += kChipGap + chips[last].box.w;
        }
        double x = (viewWidth - rowW) * 0.5;
        for (std::size_t i = first; i <= last; ++i) {
            chips[i].box.x = x;
            chips[i].box.y = y;
            x += chips[i].box.w + kChipGap;
        }
        y += kChipHeight + kChipGap;
        first = last + 1;
    }
    return chips;
}

void App::drawShortcutDock(Canvas& canvas, bool freeMouse, Vec2 mouse) {
    for (const ShortcutChip& chip : shortcutChips(canvas.width(), canvas.height())) {
        const bool live = !chip.id.empty();
        const bool hovered = freeMouse && live && insideInclusive(chip.box, mouse);
        const bool pressed = hovered && pressedControl_ == "chip_" + chip.id;

        // A solid dark pill; the ones that DO something light up under the
        // pointer, the ones that only tell stay as they are.
        const std::uint32_t body = hovered ? 0x1F5A3Au : 0x0F2A1Bu;
        plate(canvas, chip.box, body, chip.box.h * 0.5, borderOf(body), 2.5);

        const double capW = std::max(kCapMinWidth, chipTextWidth(chip.cap) + kCapPadding);
        const double capX = chip.box.x + kChipInset;
        const double capY = chip.box.y + (chip.box.h - kCapHeight) * 0.5 - 1.0;
        const double press = pressed ? 2.0 : 0.0;
        // The cap's lip first, then its face over it, which is the whole
        // keycap: a face that sits 3px above its own shadow.
        plate(canvas, Rect{capX, capY + 3.0, capW, kCapHeight}, 0x9A9A9Au, 7.0,
              borderOf(0x9A9A9Au), 2.0);
        const std::uint32_t face = hovered ? 0xFFFFFFu : 0xF0F0F0u;
        plate(canvas, Rect{capX, capY + press, capW, kCapHeight}, face, 7.0, borderOf(face),
              2.0);
        TextStyle cap;
        cap.size = kChipTextSize;
        cap.align = Align::Centre;
        cap.fill = 0x262626u;
        cap.strokeWidth = 0;
        text(canvas, chip.cap, capX + capW * 0.5, capY + kCapHeight * 0.5 + press, cap);

        TextStyle label;
        label.size = kChipTextSize;
        text(canvas, chip.label, capX + capW + 8.0, chip.box.y + chip.box.h * 0.5, label);
    }
}

void App::updateTrialPicker() {
    if (window_.keyPressed(Key::Escape)) {
        trialPickerOpen_ = false;
        return;
    }
    if (!window_.mouseReleased(MouseButton::Left)) return;
    const TrialPickerLayout layout = trialPickerLayout(
        window_.width(), window_.height(), trialRefreshingPicker_);
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    if (hit(closeButtonHit(layout.panel, window_), mouse)) {
        trialPickerOpen_ = false;
        return;
    }
    if (hit(layout.route, mouse)) {
        trialRefreshingPicker_ = !trialRefreshingPicker_;
        selectedTrialFloor_ = trialRefreshingPicker_
                                  ? std::clamp(net_.trialProgress().unlockedFloor,
                                               kTrialPermanentFloorCount + 1, kTrialFloorCount)
                                  : std::clamp(net_.trialProgress().unlockedFloor,
                                               1, kTrialPermanentFloorCount);
        return;
    }
    if (hit(layout.start, mouse) &&
        selectedTrialFloor_ <= net_.trialProgress().unlockedFloor) {
        trialStartFloor_ = selectedTrialFloor_;
        trialPickerOpen_ = false;
        startGame();
        return;
    }
    const int firstFloor = trialRefreshingPicker_ ? kTrialPermanentFloorCount + 1 : 1;
    for (std::size_t i = 0; i < layout.floors.size(); ++i) {
        const int floor = firstFloor + static_cast<int>(i);
        if (hit(layout.claims[i], mouse)) {
            if (net_.trialProgress().claimable[static_cast<std::size_t>(floor - 1)]) {
                trialRewardPreviewFloor_ = 0;
                net_.claimTrialReward(floor);
            } else {
                trialRewardPreviewFloor_ = floor;
                selectedTrialFloor_ = floor;
            }
            return;
        }
        if (hit(layout.floors[i], mouse) && floor <= net_.trialProgress().unlockedFloor) {
            selectedTrialFloor_ = floor;
        }
    }
}

void App::drawTrialPicker(Canvas& canvas) {
    canvas.save();
    setFill(canvas, kInk, 0.72);
    canvas.fillRect(0, 0, static_cast<float>(canvas.width()), static_cast<float>(canvas.height()));
    const TrialPickerLayout layout = trialPickerLayout(
        canvas.width(), canvas.height(), trialRefreshingPicker_);
    const Rect& panel = layout.panel;

    // A menu card like every other: its frame, the inset boxes on it and the
    // controls' rims are all borderOf(the skin's fill) -- see menu_theme.h.
    const PanelSkin& skin = trialRefreshingPicker_ ? kRefreshingTrialsSkin : kTrialsSkin;
    panelCard(canvas, panel, skin);
    panelTitle(canvas, panel, trialRefreshingPicker_ ? "Refreshing Trials" : "Trial Grounds");

    TextStyle small = labelStyle(13.0, kPaper);
    small.align = Align::Centre;
    const Rect blessing{panel.x + 28.0, panel.y + 62.0, panel.w - 56.0, 52.0};
    fillRound(canvas, blessing, kMenuRadius, skin.border);
    text(canvas, "Blessing: Purger of the Corruption",
         blessing.x + blessing.w * 0.5, blessing.y + 17.0, small);
    TextStyle caption = small;
    caption.size = 11.0;
    text(canvas, trialBuffLabel(net_.trialProgress().buff),
         blessing.x + blessing.w * 0.5, blessing.y + 38.0, caption);

    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    ButtonStyle routeStyle;
    routeStyle.fill = skin.border;
    routeStyle.textSize = 14.0;
    const std::string routeLabel = trialRefreshingPicker_ ? "<  Permanent Trials"
                                                          : "Enter Refreshing Trials  >";
    button(canvas, layout.route, routeLabel, hit(layout.route, mouse), false, routeStyle);
    if (trialRefreshingPicker_) {
        TextStyle reset = small;
        reset.align = Align::Right;
        text(canvas, "Resets with each trial update",
             panel.right() - 26.0, layout.route.y + 15.0, reset);
    }

    const int firstFloor = trialRefreshingPicker_ ? kTrialPermanentFloorCount + 1 : 1;
    for (std::size_t i = 0; i < layout.floors.size(); ++i) {
        const int floor = firstFloor + static_cast<int>(i);
        const Rect& cell = layout.floors[i];
        const bool locked = floor > net_.trialProgress().unlockedFloor;
        ButtonStyle style;
        style.fill = locked ? 0x464250u : rarityColor(trialRarity(floor));
        style.outlineWidth = selectedTrialFloor_ == floor ? 5.0 : 3.0;
        style.textSize = trialRefreshingPicker_ ? 17.0 : 14.0;
        const bool compact = cell.w < 180.0;
        const std::string label = locked
                                      ? "Floor " + std::to_string(floor) + "  -  Locked"
                                      : (compact ? "F" : "Floor ") + std::to_string(floor) +
                                            (compact ? "  " : "  |  ") + trialFloorLabel(floor) +
                                            (compact ? "  " : "  |  ") +
                                            std::to_string(net_.trialProgress().bestStars[
                                                static_cast<std::size_t>(floor - 1)]) +
                                            (compact ? "/9" : "/9 stars");
        button(canvas, cell, "", !locked && hit(cell, mouse), false, style);
        TextStyle floorText = small;
        floorText.size = compact ? 10.5 : (trialRefreshingPicker_ ? 17.0 : 13.0);
        floorText.fill = locked ? 0xC4C0CAu : 0xFFFFFFu;
        text(canvas, label, cell.x + cell.w * 0.5,
             cell.y + std::max(16.0, (cell.h - layout.claims[i].h - 8.0) * 0.5), floorText);

        ButtonStyle claimStyle;
        const bool claimable = net_.trialProgress().claimable[static_cast<std::size_t>(floor - 1)];
        claimStyle.fill = claimable ? 0x45B85Au : 0x5A5861u;
        claimStyle.textSize = 13.0;
        button(canvas, layout.claims[i], "Claim Rewards", hit(layout.claims[i], mouse), false,
               claimStyle);
    }

    TextStyle section = small;
    section.align = Align::Left;
    section.size = 12.0;
    text(canvas, "Clear 3 rooms with " + std::to_string(kTrialStarsToUnlockNextFloor) +
                     "+ stars to advance",
         panel.x + 30.0, panel.y + 198.0, section);

    const std::string description =
        std::string(trialIsWaveFloor(selectedTrialFloor_) ? "Wave floor" : "Introduction floor") +
        "  |  3 chambers  |  Final chamber: " +
        std::to_string(trialMobCount(selectedTrialFloor_, 3)) + " enemies across " +
        std::to_string(trialWaveCount(selectedTrialFloor_, 3)) + " wave" +
        (trialWaveCount(selectedTrialFloor_, 3) == 1 ? "" : "s");
    const NetClient::TrialRewardReceipt& receipt = net_.trialReward();
    std::string footer = description;
    if (trialRewardPreviewFloor_ > 0) {
        const int floor = trialRewardPreviewFloor_;
        const auto stars = trialBaseRewardStars(floor) + trialFullRewardStars(floor);
        const auto xp = trialBaseRewardXp(floor) + trialFullRewardXp(floor);
        const auto petals = trialBaseRewardPetals(floor) + trialFullRewardPetals(floor);
        footer = "Floor " + std::to_string(floor) + " 9-star rewards: " +
                 std::to_string(stars) + " stars  |  " +
                 std::to_string(static_cast<std::uint64_t>(xp)) + " XP  |  " +
                 std::to_string(petals) + " " +
                 std::string(rarityLabel(trialRewardRarity(floor))) + " " +
                 titleCaseId(std::string(
                     trialRewardPetal(floor))) + " petals";
    } else if (receipt.known) {
        if (receipt.ok) {
            footer = "Floor " + std::to_string(receipt.floor) + " claimed: " +
                     std::to_string(receipt.stars) + " stars  |  " +
                     std::to_string(static_cast<std::uint32_t>(receipt.xp)) + " XP  |  " +
                     std::to_string(receipt.petals) + " " +
                     std::string(rarityLabel(trialRewardRarity(receipt.floor))) + " " +
                     titleCaseId(receipt.petal) +
                     " petals" + (receipt.fullBonus ? "  |  Includes 9-star bonus" : "");
        } else {
            footer = receipt.reason;
        }
    }
    text(canvas, footer, panel.x + panel.w * 0.5, panel.bottom() - 87.0, small);
    ButtonStyle startStyle;
    const bool canStart = selectedTrialFloor_ <= net_.trialProgress().unlockedFloor;
    startStyle.fill = canStart ? 0x45B85Au : 0x514E58u;
    startStyle.textSize = 16.0;
    button(canvas, layout.start, canStart ? "Start Floor" : "Floor Locked",
           canStart && hit(layout.start, mouse), false, startStyle);
    panelClose(canvas, layout.close, hit(closeButtonHit(panel, window_), mouse));
    canvas.restore();
}

void App::drawPrestigeButton(Canvas& canvas, const Rect& box, bool hovered, bool pressed) {
    if (box.w <= 0.0) return;
    const bool up = prestigeOn();
    ButtonStyle style;
    style.fill = kPrestigeYellow;
    // Drawn as the picker draws a chosen tab: darker with a heavier outline
    // while it is up, so the two states differ by more than the arrow.
    if (up) style.fill = hsvScale(style.fill, 0.85);
    style.outlineWidth = up ? 5.0 : 4.0;
    button(canvas, box, "", hovered, pressed, style);

    // Up to prestige, down to come back: the arrow points where a click goes.
    const double cx = box.x + box.w * 0.5;
    const double cy = box.y + box.h * 0.5;
    const double half = box.h * 0.26;
    const double dir = up ? 1.0 : -1.0;
    const double shaftW = half * 0.55;
    setFill(canvas, kPrestigeArrowInk);
    canvas.beginPath();
    canvas.moveTo(static_cast<float>(cx), static_cast<float>(cy + dir * half));
    canvas.lineTo(static_cast<float>(cx + half), static_cast<float>(cy));
    canvas.lineTo(static_cast<float>(cx + shaftW * 0.5), static_cast<float>(cy));
    canvas.lineTo(static_cast<float>(cx + shaftW * 0.5), static_cast<float>(cy - dir * half));
    canvas.lineTo(static_cast<float>(cx - shaftW * 0.5), static_cast<float>(cy - dir * half));
    canvas.lineTo(static_cast<float>(cx - shaftW * 0.5), static_cast<float>(cy));
    canvas.lineTo(static_cast<float>(cx - half), static_cast<float>(cy));
    canvas.fill();
}

namespace {

/// game-icons.net lorc/trophy (CC BY 3.0, credited on the Credits tab), on a
/// 512-unit square.
constexpr const char* kTrophyIconPath =
    "M256.156 21.625c-45.605 0-86.876 2.852-117.22 7.563-15.17 2.355-27.554 5.11-36.874 8.53-4.66 1.71-8.568 3.515-11.968 6.094-3.238 2.457-6.65 6.36-6.97 11.75h-.75c0 10.08.362 20.022 1.064 29.813H57.53c-.12-7.952.003-15.922.376-23.875l-26.812-6.28C22.55 161.892 64.1 265.716 140.564 339.655l15.655-29.594a250.817 250.817 0 0 1-12.157-10.75 143.483 143.483 0 0 1 19.28-16.843c13.468 13.172 28.182 23.565 43.813 30.655 22.114 17.744 8.053 29.368-23.5 36.25 58.863 10.6 38.948 62.267-14.125 92.313-2.14.27-4.256.523-6.28.812-12.047 1.718-21.876 3.71-29.406 6.25-3.765 1.27-6.958 2.6-9.906 4.656-2.95 2.055-6.626 5.705-6.626 11.406 0 5.702 3.677 9.32 6.626 11.375 2.948 2.055 6.14 3.387 9.906 4.657 7.53 2.54 17.36 4.532 29.406 6.25 24.094 3.436 56.784 5.53 92.906 5.53 36.123 0 68.812-2.094 92.906-5.53 12.048-1.718 21.877-3.71 29.407-6.25 3.764-1.27 6.957-2.602 9.905-4.656 2.948-2.055 6.625-5.674 6.625-11.375 0-5.702-3.677-9.352-6.625-11.407-2.948-2.055-6.14-3.387-9.906-4.656-7.53-2.54-17.36-4.532-29.408-6.25-2.013-.287-4.12-.544-6.25-.813-53.076-30.045-72.99-81.71-14.125-92.312-31.568-6.886-45.63-18.522-23.468-36.28 15.74-7.15 30.547-17.655 44.092-30.97 6.648 4.773 12.84 10.038 18.47 15.72a300.791 300.791 0 0 1-12.72 12.217l16.188 29.594c79.118-71.955 116.195-179.53 110.03-285l-27.342 7.97c.45 7.61.64 15.19.562 22.75h-25.594a416.913 416.913 0 0 0 1.063-29.814h-.75c-.323-5.39-3.763-9.293-7-11.75-3.402-2.58-7.31-4.383-11.97-6.093-9.32-3.422-21.704-6.177-36.875-8.532-30.342-4.71-71.613-7.563-117.22-7.563zm0 18.688c44.822 0 85.426 2.854 114.344 7.343 14.46 2.245 26.06 4.932 33.313 7.594 1.04.382 1.775.75 2.625 1.125-.85.375-1.58.742-2.625 1.125-7.252 2.662-18.854 5.38-33.313 7.625-28.918 4.49-69.522 7.344-114.344 7.344-44.82 0-85.425-2.855-114.344-7.345-14.46-2.245-26.06-4.963-33.312-7.625-1.05-.386-1.77-.748-2.625-1.125.853-.376 1.577-.74 2.625-1.125 7.252-2.662 18.853-5.35 33.313-7.594 28.918-4.49 69.522-7.343 114.343-7.343zm-197.25 71.874H86.25c8.057 57.878 28.23 108.83 56.188 146.25-6.974 5.74-13.407 11.968-19.188 18.688-38.648-46.456-59.042-104.647-64.344-164.938zm367.188 0h27C447.51 171.82 425.336 228.34 388.03 275a158.506 158.506 0 0 0-17.842-16.97c27.81-37.38 47.873-88.175 55.906-145.842z";

}  // namespace

void App::drawTrialsButton(Canvas& canvas, const Rect& box, bool hovered, bool pressed) {
    if (box.w <= 0.0) return;
    // The Trial Grounds card's own purple, so the button reads as the card
    // it opens.
    ButtonStyle style;
    style.fill = kTrialsSkin.fill;
    button(canvas, box, "", hovered, pressed, style);

    static const Path2D trophy = svgPathData(kTrophyIconPath);
    const double size = box.h * 0.62;
    canvas.save();
    canvas.translate(static_cast<float>(box.x + box.w * 0.5),
                     static_cast<float>(box.y + box.h * 0.5));
    canvas.scale(static_cast<float>(size / 512.0), static_cast<float>(size / 512.0));
    canvas.translate(-256.0f, -256.0f);
    setFill(canvas, kPaper);
    canvas.fill(trophy);
    canvas.restore();
}

void App::drawTitleXpBar(Canvas& canvas, const Rect& track) {
    // Gauge.ts strokes a line along the track's middle with round caps: the
    // track as thick as the gauge, the fill at eight tenths of it. Here they
    // are the pills those strokes paint, a cap reaching half a stroke's width
    // past each end -- so the fill's own ends sit inside the track's.
    const double h = track.h;
    const double middle = track.y + h * 0.5;
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(track.x - h * 0.5), static_cast<float>(track.y),
                     static_cast<float>(track.w + h), static_cast<float>(h),
                     static_cast<float>(h * 0.5));
    setFill(canvas, kTitleXpTrack);
    canvas.fill();

    if (titleXpShown_ > 0) {
        const double thick = h * kTitleXpFillThickness;
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(track.x - thick * 0.5),
                         static_cast<float>(middle - thick * 0.5),
                         static_cast<float>(track.w * titleXpShown_ + thick),
                         static_cast<float>(thick), static_cast<float>(thick * 0.5));
        setFill(canvas, kTitleXpFill, std::min(1.0, titleXpShown_ / kTitleXpFadeBelow));
        canvas.fill();
    }

    // ALT for the exact figures, as on the in-game bar.
    const LevelProgress progress = levelFromTotalXp(net_.profile().totalXp);
    const bool altHeld = window_.keyDown(Key::LeftAlt) || window_.keyDown(Key::RightAlt);
    TextStyle label;
    label.size = std::max(h * kTitleXpTextShare, kTitleXpMinTextSize);
    label.align = Align::Centre;
    label.baseline = Baseline::Middle;
    text(canvas,
         altHeld ? "Lvl " + std::to_string(progress.level) + " - " +
                       formatWhole(progress.xpIntoLevel) + "/" + formatWhole(progress.xpForNext)
                 : "Lvl " + std::to_string(progress.level) + " Flower",
         track.x + track.w * 0.5, middle, label);
}

// ---------------------------------------------------------------------------
// The daily-login card
// ---------------------------------------------------------------------------

const SvgDocument* App::streakStar(std::uint32_t fill) {
    auto cached = streakStars_.find(fill);
    if (cached != streakStars_.end()) return cached->second->empty() ? nullptr : cached->second.get();

    // The game-icons.net 'stars' glyph, the same one the menu strip uses, but
    // stroked and tinted: the card's star has a thick black outline and a fill
    // that says whether today has been claimed, and renderFitted cannot
    // recolour a document after the fact.
    //
    // TWO paths, stroke-only then fill-only, because SVG paints fill under
    // stroke and the reference paints stroke under fill. One path would show
    // the whole 36-unit stroke instead of the outer half of it, and the star
    // would read as an outline with a small yellow centre.
    static const char* kStarPath =
        "M256 38.013c-22.458 0-66.472 110.3-84.64 123.502-18.17 13.2-136.674 20.975-143.614 "
        "42.334-6.94 21.358 84.362 97.303 91.302 118.662 6.94 21.36-22.286 136.465-4.116 149.665 "
        "18.17 13.2 118.61-50.164 141.068-50.164 22.458 0 122.9 63.365 141.068 50.164 18.17-13.2"
        "-11.056-128.306-4.116-149.665 6.94-21.36 98.242-97.304 91.302-118.663-6.94-21.36-125.444"
        "-29.134-143.613-42.335-18.168-13.2-62.182-123.502-84.64-123.502z";
    char colour[8];
    std::snprintf(colour, sizeof colour, "#%06x", fill & 0xFFFFFFu);
    const std::string svg =
        std::string("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 512 512\">"
                    "<path fill=\"none\" stroke=\"#000000\" stroke-width=\"36\" "
                    "stroke-linejoin=\"round\" d=\"") + kStarPath +
        "\"/><path stroke=\"none\" fill=\"" + colour + "\" d=\"" + kStarPath + "\"/></svg>";
    auto document = std::make_shared<SvgDocument>(SvgDocument::fromString(svg));
    cached = streakStars_.emplace(fill, std::move(document)).first;
    return cached->second->empty() ? nullptr : cached->second.get();
}

void App::drawDailyStreak(Canvas& canvas, double time) {
    const DailyStreak& streak = net_.dailyStreak();
    if (!streak.known) return;

    constexpr double kWidth = 220.0;
    constexpr double kHeight = 150.0;
    constexpr double kBorder = 4.0;
    const Rect card{canvas.width() - kWidth - 16.0, 16.0, kWidth, kHeight};

    // Border and body as two filled rounded rects rather than a stroke: that is
    // how the reference draws it, and a centred stroke would round differently.
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(card.x), static_cast<float>(card.y),
                     static_cast<float>(card.w), static_cast<float>(card.h), 3.0f);
    setFill(canvas, shade(kStreakPanel, 0.7));
    canvas.fill();
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(card.x + kBorder), static_cast<float>(card.y + kBorder),
                     static_cast<float>(card.w - kBorder * 2),
                     static_cast<float>(card.h - kBorder * 2), 1.0f);
    setFill(canvas, kStreakPanel);
    canvas.fill();

    // The streak runs 1..5 and then starts the cycle again; the star shows
    // where in that cycle today's reward sits, not the streak's raw length.
    const int cycleDay = streak.streak > 0 ? ((streak.streak - 1) % 5) + 1 : 0;
    const double starX = card.x + card.w * 0.5;
    const double starY = card.y + 40.0;
    const std::uint32_t fill =
        cycleDay > 0 ? (streak.newDay ? 0xFFF28Au : 0xFFE65Du) : 0x8A4858u;

    // A short wobble to celebrate a fresh claim, easing out as it runs down.
    // Keyed on when the card first had something to say rather than on
    // `newDay`, which stays true for the whole session and would otherwise
    // wobble forever.
    if (streakSeenAt_ < 0) streakSeenAt_ = time;
    const double pulseLeft = streak.newDay ? kStreakPulseSeconds - (time - streakSeenAt_) : 0.0;
    const double radius =
        pulseLeft > 0
            ? 22.0 * (1.0 + std::sin(time * 1000.0 / 140.0) * 0.08 *
                                (pulseLeft / kStreakPulseSeconds))
            : 22.0;
    if (const SvgDocument* star = streakStar(fill)) {
        star->renderFitted(canvas, static_cast<float>(starX - radius),
                           static_cast<float>(starY - radius),
                           static_cast<float>(radius * 2.0), static_cast<float>(radius * 2.0),
                           0.0f);
    }
    if (cycleDay > 0) {
        TextStyle number;
        number.size = 16.0;
        number.align = Align::Centre;
        text(canvas, std::to_string(cycleDay), starX, starY + 1.0, number);
    }

    const std::int64_t now = wallClockMillis();
    const bool claimed = now < streak.nextClaimAtMillis;

    TextStyle status;
    status.size = 13.0;
    status.align = Align::Centre;
    status.baseline = Baseline::Top;
    status.fill = claimed ? kPaper : kWarning;
    text(canvas,
         claimed ? ("Claimed · Day " + std::to_string(streak.streak)) : "Ready to claim!",
         card.x + card.w * 0.5, card.y + 74.0, status);

    TextStyle countdown;
    countdown.size = 11.0;
    countdown.align = Align::Left;
    countdown.baseline = Baseline::Top;
    text(canvas,
         claimed ? ("Next: " + formatDuration(streak.nextClaimAtMillis - now)) : "Next: now",
         card.x + 12.0, card.y + 100.0, countdown);
    text(canvas, "Resets: " + formatDuration(streak.streakExpiresAtMillis - now),
         card.x + 12.0, card.y + 120.0, countdown);
}

} // namespace flix
