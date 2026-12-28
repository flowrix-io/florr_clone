#pragma once
// App owns the window, the connection and the current screen. Start with
// App::frame in app_frame.cpp to follow one pass through input and drawing.
// Each screen keeps its layout and hit tests together in its own app_*.cpp.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "canvas.h"
#include "svg.h"
#include "window.h"

#include "client/camera.h"
#include "client/net_client.h"
#include "client/ui/context_menu.h"
#include "client/ui/text_select.h"
#include "client/render/darkness.h"
#include "client/render/sprites.h"
#include "client/render/world_renderer.h"
#include "client/ui/menus.h"
#include "client/ui/mobile_controls.h"
#include "client/ui/tutorial.h"
#include "shared/game/map_elements.h"
#include "shared/core/types.h"

namespace flix {

class ContentRegistry;

enum class Screen : std::uint8_t {
    Connecting, ///< reaching the server and handshaking
    Login,      ///< username/password, or resuming a stored session
    Lobby,      ///< logged in: loadout, inventory, and the play button
    Playing,
    Dead, ///< the death card, over a frozen world
    Disconnected,
    /// Signed out because the account signed in on another tab or device;
    /// offers to take it back and play here instead.
    Replaced,
};

struct AppConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 2096;
    std::string dataDir = "data";
    /// Where the session token and the chosen flower name are remembered
    /// between runs, so a returning player is asked for neither again. Only
    /// the token is stored -- never the password.
    std::string sessionFile = ".florr-session";
    int windowWidth = 1280;
    int windowHeight = 720;

    /// Render this many frames, write the last one to `screenshotPath`, and
    /// exit. For testing what the client actually draws without needing a
    /// display, a window server, or screen-recording permission. A run with a
    /// `screenshotPath` never puts a window on screen -- see App::start.
    int screenshotAfterFrames = 0;
    std::string screenshotPath;
    /// Log in and join automatically, so a screenshot run reaches the game
    /// rather than sitting on the login form.
    std::string autoUsername;
    std::string autoPassword;
    /// Open this menu on the way in. Only useful with --screenshot: a panel is
    /// the one part of the client a scripted run cannot otherwise reach.
    MenuId autoMenu = MenuId::None;
    /// Whether a scripted login goes straight into a game. Cleared by --lobby,
    /// which is the only way to photograph the title screen of a client that
    /// has credentials -- otherwise it joins before the first frame is drawn.
    bool autoJoin = true;
    /// Test/screenshot route: 1 opens permanent trials and 2 opens refreshing
    /// trials after login. Zero leaves the lobby alone.
    int autoTrialPickerPage = 0;
    /// Where a scripted join lands: a spawn-picker id -- a door such as
    /// `garden`, or a qualified `<map>:<door>` -- or "pvp"/"maze" for the two
    /// realms that are destinations rather than places on the map. Empty means
    /// the beginner ground. The only way a --screenshot run can photograph the
    /// arena or the maze, which no scripted run can otherwise walk to.
    std::string autoSpawn;
    /// Join the prestige twin of autoSpawn's door (shared/game/prestige.h).
    /// Like --spawn, for this join only: never written back to the settings.
    bool autoPrestige = false;
    /// Ignore any stored session and start on the login form. The only way to
    /// photograph the auth screen once a machine has logged in once.
    bool forceLogin = false;
    /// Paint the frame/ping/position counters whatever the Settings panel's
    /// "Show Performance Stats" switch says -- see statsVisible().
    bool showStats = false;
    /// Put the touch controls up whatever the settings file and the device
    /// say. A desktop window reports a mouse and gets no stick, so this is the
    /// only way a screenshot run can photograph them.
    bool forceTouchControls = false;
    /// Force the death card up as soon as the auto-join lands. There is no
    /// other way for a scripted run to photograph it: reaching it for real
    /// means being killed, which a `--frames` run cannot arrange.
    bool autoDead = false;
    /// Open the Infinite's fullscreen map as soon as the flower stands in an
    /// endless realm (with --spawn infinite): the map is otherwise out of a
    /// screenshot run's reach, as it opens on a click.
    bool autoWorldMap = false;
    /// Force the tutorial card up on the way in, whole and on the first frame.
    ///
    /// A scripted run gets no tutorial without this. The TypeScript client had
    /// the same problem from the other side -- the overlay covered a quarter
    /// of every in-game shot -- and its parity harness answered it by writing
    /// `tutorial_completed` before the join and clearing it for the one shot
    /// that wanted the card. This flag is that switch, and a scripted login is
    /// what it is off for: a real player with no settings file still meets the
    /// tutorial on their first game.
    bool autoTutorial = false;
    /// Transcript lines to seed before the first frame, newest last. The chat
    /// box is the one surface whose content a screenshot run cannot arrange --
    /// it needs a second player to say something -- and it is where the
    /// server's markup lands, so the parity rig needs a way to put a known
    /// line in it. Delivered exactly as a server line would be, markup and
    /// all, so what is photographed is the real parse and the real layout.
    std::vector<std::string> seedChat;
    /// The same, on a chosen channel and under a chosen sender, so the
    /// channel tags and colours can be photographed too.
    struct ChannelLine {
        net::ChatChannel channel = net::ChatChannel::System;
        std::string author;
        std::string text;
    };
    std::vector<ChannelLine> seedChannelChat;
    /// Start with the chat line open, holding this draft -- the open box is
    /// otherwise out of a screenshot run's reach.
    bool autoChatOpen = false;
    std::string autoChatDraft;
    /// ...with the format bar up in the box.
    bool autoChatFormat = false;

    /// Treat the browser's input as possibly synthetic: a mouse that does not
    /// move like a physical one, or a touch a script made, lands at a random
    /// point, and keys faster than a person types are dropped
    /// (Window::setInputGuard). Set only by the online web
    /// client's release build -- the one production serves -- so the dev
    /// build, the offline page and the headless rigs that drive a page with
    /// dispatched events are untouched.
    bool inputGuard = false;

    /// Enables or disables admin for this account in a build that owns its
    /// server locally.
    ///
    /// Set only by the single-file offline build, where the server object is
    /// in this very process and the call reaches it directly. Its presence is
    /// also what puts the Admin toggle in Settings > Advanced: a client
    /// dialling a real server has no hook, so it offers no button, and there
    /// is nothing on the wire for one to press anyway. Takes this client's
    /// session token -- which account that is, the server works out for
    /// itself, so no name is ever what aims the change -- plus the desired
    /// state, and reports whether the change landed.
    std::function<bool(const std::string& sessionToken, bool enabled)> setAdmin;

    /// Adds a petal or mob designed in the skin studio to this build's own
    /// game.
    ///
    /// Set only by the single-file offline build, for the reason setAdmin is:
    /// the server is in this very process, and the world is nobody else's.
    /// Its presence is what puts "Add to game" on the studio's petal and mob
    /// designs; a client dialling a real server has no hook and shows only
    /// Export, so nothing a network build sends can add content to anyone's
    /// game. Takes this client's session token (the account the page credits
    /// the new petal to), the kind, the id the entry is filed under and the
    /// entry itself (creationEntry's JSON). Returns whether it was added, and
    /// in `message` what to tell the player either way. On success the page
    /// reloads with the content in it.
    std::function<bool(const std::string& sessionToken, SkinKind kind, const std::string& id,
                       const std::string& entryJson, std::string& message)>
        addCreation;
};

class App {
  public:
    // Initialize the game client.
    // Time O(1), space O(1).
    App();
    // Release client resources.
    // Time O(1), space O(1).
    ~App();

    /// Opens the window, which paints the loader. start() does this itself; a
    /// page calls it first and yields, so the loader is seen while the rest
    /// loads (client/web/after_paint.h).
    /// Open the window.
    /// Time O(bytes), space O(bytes).
    bool openWindow(const AppConfig&, std::string& errorOut);

    /// Loads content, opens the window, and connects. Returns false with
    /// `errorOut` set if any of those cannot be done.
    /// Start the client and load its resources.
    /// Time O(contentBytes + T), space O(contentBytes + S) (including resource loading).
    bool start(const AppConfig&, std::string& errorOut);

    /// Runs until the window closes.
    /// Run the client event loop.
    /// Time O(iterations + T), space O(S) (including step() and shutdown()).
    void run();

    /// One frame. Returns false once the app is finished -- the window closed,
    /// or a --frames run reached its count. run() is a loop over this; the
    /// emscripten build cannot own the loop (the browser does) and drives this
    /// from a requestAnimationFrame callback instead.
    /// Advance the client by one frame.
    /// Time O(events + T), space O(S) (including the frame).
    bool step();

    /// Writes the settings and session files.
    ///
    /// Separate from shutdown() because the browser build has no way out to
    /// save on: the tab is closed or reloaded and step() is simply never
    /// called again, so the page's unload handler calls this instead.
    /// Save the current client state.
    /// Time O(T), space O(S) (including save() and settingsPath()).
    void persist();

    /// Finishes: saves, as persist() does. run() does this on the way out; the
    /// emscripten build calls it when step() first returns false.
    /// Shut down the client.
    /// Time O(T), space O(S) (including persist()).
    void shutdown();

  private:
    // The order of these phases is in app_frame.cpp.
    // Process input, update the game and render a frame.
    // Time O(events + T), space O(S) (including updates and drawing).
    void frame(double dt);
    // Limit the render scale.
    // Time O(1), space O(1).
    static double cappedRenderScale(const Window&, double chosen);
    // Check whether the game world is visible.
    // Time O(1), space O(1).
    bool showingWorld() const;
    // Refresh the designs.
    // Time O(items + T), space O(S) (including refreshPetal() and refreshMob()).
    void refreshDesigns();
    // Start collecting input for the frame.
    // Time O(bands + items * bytes), space O(bands + bytes).
    void beginInputFrame();
    // Update the frame stats.
    // Time O(bytes + items log items), space O(items).
    void updateFrameStats();
    // Set up the canvas for the frame.
    // Time O(1), space O(1).
    Canvas& prepareCanvas();
    // Update the touch controls.
    // Time O(T), space O(S) (including update() and releaseLost()).
    void updateTouchControls(double dt);
    // Update the world view.
    // Time O(n^2), space O(1).
    void updateWorldView(double easeStep);
    // Update the screen.
    // Time O(T), space O(S) (including updateConnecting() and updateLogin()).
    void updateScreen(double dt);
    // Update the render options.
    // Time O(n^3), space O(bytes).
    double updateRenderOptions(bool inWorld);
    // Respond to menu actions.
    // Time O(T), space O(S) (including nearbyNpc() and leaveToTitle()).
    void handleMenuRequests(bool inWorld);
    // Start the draw.
    // Time O(items * bytes), space O(bytes).
    void beginDraw();
    // Prepare the world for rendering.
    // Time O(T), space O(S) (including tallyRunLoot() and applyLootAdjustments()).
    Vec2 prepareWorld(double dt, double zoomTarget);
    // Prepare the terrain cache for a zoom change.
    // Time O(n^3), space O(bytes).
    void prepareZoomCache(double target);
    // Render the world overlays.
    // Time O(n^3), space O(height).
    void drawWorldOverlays(Canvas& canvas);
    // Render the game panels.
    // Time O(T), space O(S) (including drawChat() and drawWorldMap()).
    void drawGamePanels(Canvas& canvas, double dt);
    // Render the title panels.
    // Time O(T), space O(S) (including drawTitleBackground() and drawLogin()).
    void drawTitlePanels(Canvas& canvas, double dt);
    // Send a ping when the timer expires.
    // Time O(bytes + frames), space O(bytes).
    void pingIfDue();
    // Collect the canvas stats.
    // Time O(items), space O(1).
    void collectCanvasStats();

    // Process incoming server messages.
    // Time O(bytes + T), space O(bytes + S) (including poll() and onReconnected()).
    void pollNetwork();

    // Update the connection screen.
    // Time O(bytes + frames), space O(bytes).
    void updateConnecting();
    // Process sign-in screen input.
    // Time O(bytes + T), space O(bytes + S).
    void updateLogin(double dt);
    // Update the lobby.
    // Time O(items * bytes + doors * bytes + T), space O(bytes + S).
    void updateLobby();
    // Update the game while the player is alive.
    // Time O(T), space O(S) (including updateWorldMap() and celebrateDiscoveries()).
    void updatePlaying(double dt);
    // Update the death screen.
    // Time O(T), space O(S) (including pressSquadInvite() and scrollChat()).
    void updateDead(double dt);
    // Update the session replacement screen.
    // Time O(n), space O(bytes).
    void updateSessionReplaced();

    // Render the sign-in screen.
    // Time O(bytes + T), space O(bytes + S).
    void drawLogin(Canvas&, double time);
    // Render the lobby.
    // Time O(items * bytes + choices * bytes + T), space O(bytes + S).
    void drawLobby(Canvas&, double time);
    // Update the trial picker.
    // Time O(items + T), space O(S).
    void updateTrialPicker();
    // Render the trial picker.
    // Time O(items * bytes + T), space O(bytes + S).
    void drawTrialPicker(Canvas&);
    /// What the lobby becomes between Ready and the server's answer: the
    /// connecting screen's layout with "Loading..." under the title.
    /// Render the loading screen.
    /// Time O(T), space O(S) (including drawTitleStatus()).
    void drawLoading(Canvas&, double time);
    /// The title with one status line under it -- the connecting screen and
    /// the loading screen, which differ only in the line.
    /// Render the title status.
    /// Time O(T), space O(S) (including text() and drawStatsCounters()).
    void drawTitleStatus(Canvas&, const std::string& status);
    /// The lobby's name field, Ready button and the two-row spawn picker,
    /// laid out once so the interaction pass and the draw pass cannot
    /// disagree about where they are. `tabs` is one rectangle per entry of
    /// pickerTabs(); `doors` is one per door of the SELECTED tab, in the
    /// order that tab's `choices` lists them.
    struct LobbyLayout {
        Rect name;
        Rect ready;
        std::vector<Rect> tabs;
        std::vector<Rect> doors;
        /// The XP gauge's track: where the fill runs from empty to full. Its
        /// rounded ends stand out half its height past both sides of this.
        Rect xp;
        /// The yellow Prestige arrow at the left end of the tab row.
        Rect prestige;
        /// The Trial Grounds trophy at the right end of the tab row, its
        /// mirror: empty until the account has discovered the trials.
        Rect trials;
    };
    // Lay out the lobby.
    // Time O(n^3), space O(bytes + choices + height).
    LobbyLayout lobbyLayout(int viewWidth, int viewHeight) const;
    /// One button of the picker's first row: a biome, or one of the three
    /// synthetic choices that stand alone. `choices` indexes spawnChoices_.
    struct PickerTab {
        std::string id;
        std::string label;
        std::uint32_t color = 0xCCCCCCu;
        std::vector<std::size_t> choices;
    };
    /// The first row, in order: every distinct biome the doors are filed
    /// under (in spawnChoices_ order), then the maze.
    /// Get the picker tabs.
    /// Time O(n^3), space O(bytes + choices) (amortized).
    std::vector<PickerTab> pickerTabs() const;
    /// Whether the next join goes to the prestige biomes: the arrow is up AND
    /// the profile holds the talent. The arrow alone is a preference that
    /// outlives a talent reset; this is what the picker and the join act on.
    /// Check whether prestige is active.
    /// Time O(1), space O(1).
    bool prestigeOn() const;
    /// The tab a spawn choice id is filed under -- the first tab for the
    /// empty choice and for any id no staged map defines.
    /// Get the picker tab.
    /// Time O(n^3), space O(bytes + choices).
    std::string pickerTabOf(const std::string& choiceId) const;
    /// What an empty spawn choice becomes: the first tab's first door.
    /// Get the default spawn choice.
    /// Time O(n^3), space O(bytes + choices).
    std::string defaultSpawnChoice() const;
    /// The title screen's chat line, bottom-left, under the icon column.
    /// Position the chat box on the title screen.
    /// Time O(1), space O(1).
    static Rect titleChatBox(int viewWidth, int viewHeight);
    // Render the chat on the title screen.
    // Time O(T), space O(S) (including drawChat() and drawChatField()).
    void drawTitleChat(Canvas&, double time);
    /// The daily-login card, top-right. Painted last, over the panels, exactly
    /// as the browser build's own always-on-top widget is.
    /// Render the daily streak.
    /// Time O(bytes + T), space O(bytes + S).
    void drawDailyStreak(Canvas&, double time);
    /// The account's level and progress into it, as a gauge between the
    /// spawn picker and the loadout bar.
    /// Render the title XP bar.
    /// Time O(bytes + items + pixels), space O(bytes + pixels).
    void drawTitleXpBar(Canvas&, const Rect& track);
    /// The yellow Prestige arrow left of the picker's tab row: up to join
    /// the prestige biomes, down to come back. Not shown until the talent is
    /// bought.
    /// Render the prestige button.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    void drawPrestigeButton(Canvas&, const Rect& box, bool hovered, bool pressed);
    // Render the trials button.
    // Time O(bytes + pixels), space O(bytes + pixels).
    void drawTrialsButton(Canvas&, const Rect& box, bool hovered, bool pressed);
    /// The frame/ping/position readout in the bottom-right corner. On the
    /// title screens it is the frame counter alone: there is no world behind
    /// them for the other lines to report on.
    /// Render the stats counters.
    /// Time O(n^2 + T), space O(bytes + S) (amortized).
    void drawStatsCounters(Canvas&, bool titleScreen);
    /// The client's recent log lines (client/console_log.h) down the left
    /// side, when Show Console Logs is on. `inGame` keeps them above the chat.
    /// Render the console logs.
    /// Time O(n^2 + T), space O(lines + bytes + S) (including textWidth() and textAtAlpha()).
    void drawConsoleLogs(Canvas&, bool inGame);
    /// Whether that readout is up. Two switches turn it on: the Settings
    /// panel's "Show Performance Stats", which is where a player finds it and
    /// which persists, and --stats, which is how a scripted run photographs it
    /// without a settings file.
    /// Check whether the stats are visible.
    /// Time O(1), space O(1).
    bool statsVisible() const;
    /// Draws the scrolling title texture behind all non-game screens.
    /// Render the title background.
    /// Time O(tiles^2 + choices * bytes + T), space O(bytes + S).
    void drawTitleBackground(Canvas&, double time);
    /// Steps and draws the petals drifting over that texture.
    /// Render the title petals.
    /// Time O(petals + T), space O(S) (including drawPetal()).
    void drawTitlePetals(Canvas&, double time);
    // Render the HUD.
    // Time O(entities + bytes + T), space O(bytes + S) (expected).
    void drawHud(Canvas&, double time);
    /// The edges of the screen going dark as the flower runs out of health.
    /// Over the world and under the HUD, like the death wash.
    /// Render the low health vignette.
    /// Time O(items + height * width), space O(height).
    void drawLowHealthVignette(Canvas&);
    /// A dark map's lights (MapData::isDark), stepped for this frame and
    /// handed to the renderer, which draws no entity outside them -- florr's
    /// first stage, see client/render/darkness.h. Before the world is drawn.
    /// Prepare the lighting mask.
    /// Time O(items + entities + sources), space O(entities + items).
    void prepareDarkness(Vec2 selfDrawn);
    /// Points the camera at `target`, held inside the map: at a side of it the
    /// camera stops and the flower moves across the screen instead.
    void followCamera(Vec2 target);
    /// The dark itself, multiplied over the world: florr's second stage.
    /// Under the death wash and the vignette.
    /// Render the darkness.
    /// Time O(n^3), space O(height).
    void drawDarkness(Canvas&);
    /// How dark that vignette should be this frame, 0 to 1, before easing.
    /// Get the low health target.
    /// Time O(1), space O(1).
    double lowHealthTarget() const;
    /// The screen-top health bars a super, eternal or apex mob in view gets,
    /// one under the other, name above each. Ultras are not bosses: they wear
    /// the ordinary bar under the body like every other mob. Returns the y
    /// under the last row, or 0 when there are none.
    /// Render the boss bars.
    /// Time O(n^2 + T), space O(n + S) (amortized).
    double drawBossBars(Canvas&, bool altHeld);
    /// An admin's announcement as a banner at the top of the screen, starting
    /// below `clearOf` when something is already there, for eight seconds
    /// after it arrives (kAnnouncementSeconds, app_hud.cpp). The game's HUD and
    /// the title screen both raise it: an announcement is for everyone signed in.
    /// Render the admin announcement.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    void drawAdminAnnouncement(Canvas&, double clearOf = 0.0);
    // Render the universal announcement.
    // Time O(bytes + pixels), space O(bytes + pixels).
    void drawUniversalAnnouncement(Canvas&, double clearOf);
    /// The nearest NPC in view offering a service whose skin is within
    /// kNpcServiceReach of `self` -- its service None when there is none.
    /// What turns the craft key into the oracle's or the trader's panel while
    /// the flower stands at one, and says which assembler it is at.
    /// Get the nearby NPC.
    /// Time O(entities), space O(1).
    NearbyNpc nearbyNpc(Vec2 self) const;
    /// Puts the session back together after the socket came back.
    ///
    /// Resume the account on the new socket. A server holding the player's
    /// flower sends JoinAccepted after sign-in. Otherwise we stay in the lobby.
    /// Restore the client state after reconnecting.
    /// Time O(bytes + T), space O(bytes + S).
    void onReconnected();

    /// The commands the SERVER has no say in: two panel toggles -- the admin
    /// dashboard's `/admin gui`, taken here only for an account the server
    /// calls an admin, and `/guild-menu` -- and a local render override,
    /// `/forcelocalplayerflags`. True when the line was one of them and must
    /// not be sent -- everything else, squad and guild lines included, is the
    /// server's to answer.
    /// Run a local chat command.
    /// Time O(bytes + T), space O(bytes + S) (expected, amortized).
    bool handleClientCommand(const std::string& message);

    /// The party bars: one small block per squadmate, stacked under the main
    /// HUD. Nothing at all when the player squads alone, which is the normal
    /// case and is why the block starts where the main HUD ends rather than
    /// reserving room for itself.
    /// Render the squad HUD.
    /// Time O(members * bytes + T), space O(bytes + S) (expected).
    void drawSquadHud(Canvas&, double time);
    /// The squad invite card under the HUD: the card and its two buttons.
    struct SquadInviteLayout {
        Rect card;
        Rect join;
        Rect ignore;
    };
    /// Where the card is drawn THIS frame -- partway in from the left while it
    /// slides in -- so a press lands on the button where it is painted.
    /// Get the squad invite layout.
    /// Time O(1), space O(1).
    SquadInviteLayout squadInviteLayout() const;
    /// Whether the card is up: an invite is waiting and has not lapsed.
    /// Check whether the squad invite is shown.
    /// Time O(1), space O(1).
    bool squadInviteShown() const;
    // Render the squad invite.
    // Time O(bytes + pixels), space O(bytes + pixels).
    void drawSquadInvite(Canvas&);
    /// The AFK check card (client/afk_view.h), drawn and stepped together.
    void drawAfkCheck(Canvas&);
    /// All the ground the chat can take, open or closed: the transcript, the
    /// channel strip over it and the line under it.
    Rect chatArea() const;
    /// Answers a press on the card's buttons. True when the press landed on
    /// the card at all, so it is not also a swing.
    /// Respond to a squad invitation.
    /// Time O(buttons + bytes + frames), space O(bytes).
    bool pressSquadInvite();
    /// One HUD avatar: the flower `netId` belongs to, drawn at `radius` around
    /// (`centreX`, `centreY`) with its own colour, face, equipment and skin.
    /// Falls back to the plain yellow face when that body is not in the stream
    /// -- a squadmate between a death and a respawn has nothing else to show.
    /// Render the HUD flower.
    /// Time O(T), space O(S) (including hitTint() and drawDeadFlower()).
    void drawHudFlower(Canvas&, std::uint32_t netId, double centreX, double centreY, double radius,
                       double time);
    /// The Infinite's Checkpoints dropdown under the minimap
    /// (shared/game/checkpoints.h): the toggle, and the card it opens.
    struct CheckpointsLayout {
        Rect toggle;
        Rect panel;
        std::array<Rect, kMaxCheckpoints> rows{};
        std::array<Rect, kMaxCheckpoints> go{};
        std::array<Rect, kMaxCheckpoints> remove{};
        Rect place;
    };
    // Lay out the checkpoints.
    // Time O(1), space O(1).
    CheckpointsLayout checkpointsLayout() const;
    /// Whether the toggle is up: a flower in an endless realm with its HUD on.
    /// Check whether the checkpoints are shown.
    /// Time O(1), space O(1).
    bool checkpointsShown() const;
    // Render the checkpoints.
    // Time O(bytes + T), space O(bytes + S).
    void drawCheckpoints(Canvas&);
    /// Asks for the list on the way into an endless realm, closes the card on
    /// the way out, and answers a press on the toggle or the card. True when
    /// the press landed on either, so it is not also a swing.
    /// Update the checkpoints.
    /// Time O(rows + T), space O(S).
    bool updateCheckpoints();
    /// Whether `pointer` is over the toggle or the open card.
    /// Check the over checkpoints.
    /// Time O(1), space O(1).
    bool overCheckpoints(Vec2 pointer) const;
    /// The Infinite's fullscreen map (app_world_map.cpp,
    /// shared/game/discovery.h): opened by clicking the minimap, it shows
    /// the endless realm's areas round the flower -- the ones anyone has
    /// discovered in their difficulty's colour and named, the rest greyed
    /// out -- and pans by dragging and zooms with the wheel or its buttons.
    struct WorldMapLayout {
        Rect panel;
        Rect map; ///< the inset the areas are drawn in
        Rect zoomIn;
        Rect zoomOut;
        Rect recentre;
        Rect explore; ///< the Explore switch, in the header
    };
    // Lay out the world map.
    // Time O(1), space O(1).
    WorldMapLayout worldMapLayout() const;
    /// Whether the map may be opened: a living flower in an endless realm
    /// that shows a minimap, with the HUD on.
    /// Check whether the world map is available.
    /// Time O(1), space O(1).
    bool worldMapAvailable() const;
    /// The minimap's box on screen.
    /// Get the minimap rectangle.
    /// Time O(1), space O(1).
    Rect minimapRect() const;
    // Open the world map.
    // Time O(1), space O(1).
    void openWorldMap();
    /// Opens the map on a press on the minimap; while it is open, answers
    /// every press, drag, wheel and Escape. True while the map is open.
    /// Update the world map.
    /// Time O(n), space O(bytes).
    bool updateWorldMap();
    // Render the world map.
    // Time O(tiles + sections + vertices + T), space O(tiles + S) (including cache misses and drawing).
    void drawWorldMap(Canvas&);
    /// Bakes the areas of zones in view the map has not got yet, nearest
    /// first, within `budgetMillis` this frame.
    /// Cache the zone outlines for the world map.
    /// Time O(n^2 + T), space O(n^2 + S) (expected, amortized).
    void bakeWorldMapZones(int zx0, int zy0, int zx1, int zy1, double budgetMillis);
    /// While the map is shut in an endless realm, bakes what it would open
    /// on round the flower, a little a frame, so it opens already drawn.
    /// Prepare the world map cache.
    /// Time O(T), space O(S) (including bakeWorldMapZones()).
    void prebakeWorldMap();
    /// Notes the zones the latest discovered-areas answer covered
    /// (worldMapAnswered_).
    /// Note the world map answers.
    /// Time O(items^2), space O(1) (expected).
    void noteWorldMapAnswers();
    /// Paints zone (i, j)'s ground into its block's picture
    /// (worldMapGround_), making the picture if it has none.
    /// Render the world map ground.
    /// Time O(T), space O(S) (including ground()).
    void paintWorldMapGround(int i, int j);
    /// Takes the areas this flower has just discovered (AreaDiscovered) and
    /// starts their celebrations: a burst over the minimap's caption now, and
    /// one over the area on the fullscreen map when it is next on it.
    /// Update the celebrate discoveries.
    /// Time O(n^2 + T), space O(S) (amortized).
    void celebrateDiscoveries();
    /// The minimap caption's burst and pop, drawn over the caption at
    /// `centre`.
    /// Render the caption celebration.
    /// Time O(items), space O(1).
    void drawCaptionCelebration(Canvas&, Vec2 centre);
    /// The caption's scale this frame: 1, or more while it pops.
    /// Get the caption pop.
    /// Time O(1), space O(1).
    double captionPop() const;
    /// The minimap in the top-right corner -- 200 design units square, the
    /// whole of the map the flower is standing on fitted into it -- with its
    /// gold border and its map caption.
    /// Render the minimap.
    /// Time O(n^2 + T), space O(bytes + S) (expected).
    void drawMinimap(Canvas&);
    /// The maze realm's map: the whole layout rasterised, corridors light and
    /// tinted by depth band, walls dark, with the same player dots the
    /// overworld map draws. Replaces the world minimap inside the maze.
    /// Render the maze minimap.
    /// Time O(entities + bytes + T), space O(bytes + S).
    void drawMazeMinimap(Canvas&, bool altHeld);
    /// The arena realm has no map to show; the reference puts the live
    /// scoreboard in the minimap's corner instead.
    /// Render the arena leaderboard.
    /// Time O(n^2 + T), space O(n + S) (including text() and arenaScoreLabel()).
    void drawArenaLeaderboard(Canvas&);
    /// The maze minimap's baked static layer, rebuilt when the maze rotates.
    /// Get the maze minimap static.
    /// Time O(items^2), space O(1).
    const Canvas* mazeMinimapStatic();
    /// The static layers of the minimap -- background, ALT spawn bands, the
    /// map's collision geometry, teleporter dots -- baked once per map rather
    /// than rescanned every frame. `rarityGlow` picks between the two bakes,
    /// with the bands and without; it is NOT part of the key, so ALT never
    /// rebakes anything.
    /// Get the minimap static.
    /// Time O(T), space O(S) (including bakeMinimap()).
    const Canvas* minimapStatic(bool rarityGlow);
    /// An endless realm's minimap, a chunk at a time: chunk (cx, cy)'s two
    /// variants (see minimapStatic_), baked on first use and kept while the
    /// flower is near. Null while not baked yet and `mayBake` is false.
    /// Get the endless minimap chunk.
    /// Time O(items + T), space O(S) (including bakeMinimap()).
    const Canvas* endlessMinimapChunk(int cx, int cy, bool rarityGlow, bool mayBake);
    /// Bakes the minimap of one window -- the whole realm, or `chunks` x
    /// `chunks` endless chunks from (windowX, windowY) -- into a plain and an
    /// ALT (spawn band) variant.
    /// Cache the minimap background.
    /// Time O(tiles + vertices + T), space O(pixels + S) (including drawing the terrain).
    void bakeMinimap(bool endless, int windowX, int windowY, int chunks, double density,
                     std::unique_ptr<Canvas>& plain, std::unique_ptr<Canvas>& glow);
    // Render the death summary.
    // Time O(bytes + T), space O(bytes + S) (expected).
    void drawDeathCard(Canvas&, double time);
    /// The waves' top of the screen, and what a dead flower is told.
    /// Render the wave HUD.
    /// Time O(n^3 + T), space O(n + S) (amortized).
    void drawWaveHud(Canvas&, double time);
    // Render the trial HUD.
    // Time O(n^2), space O(bytes + pixels).
    void drawTrialHud(Canvas&, double time);
    /// What the gauge is showing, eased after the server's few reports a second.
    double waveGaugeTimer_ = 0.0;
    double waveGaugeRed_ = 0.0;
    double waveGaugeAt_ = 0.0;
    /// The "Collected this run" panel the death card puts over the minimap.
    /// Render the loot collected this run.
    /// Time O(n^3 + T), space O(bytes + S).
    void drawRunLoot(Canvas&, double time);
    /// Counts this frame's pickups by the viewer's own flower into runLoot_.
    /// Before the renderer drains the events, which it does every frame.
    /// Tally the run loot.
    /// Time O(events * log items), space O(1).
    void tallyRunLoot();
    // Apply the loot adjustments.
    // Time O(items log items + items * log loot), space O(1).
    void applyLootAdjustments();
    // Render the chat.
    // Time O(n^2 + T), space O(bytes + S) (amortized).
    void drawChat(Canvas&, double time);
    /// The channel strip over the open chat: a tab per channel, its checkbox
    /// filtering the transcript and its name choosing where Enter sends.
    /// Render the chat channel tabs.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    void drawChatTabs(Canvas&, double bottom);
    /// The chat input slot, shared by the title screen and the game so the two
    /// cannot drift apart.
    /// Render the chat input.
    /// Time O(T), space O(S) (including chatPrefix() and inputField()).
    void drawChatField(Canvas&, Rect box, double time);
    /// The format bar along the bottom of the open chat box
    /// (client/chat_format.h): its "Aa" toggle at the line's right end and,
    /// while it is up, the bar itself.
    /// Render the chat formatting toolbar.
    /// Time O(bytes + T), space O(bytes + S).
    void drawChatFormat(Canvas&, Rect field, double time);
    /// One frame of the bar's presses and the Ctrl+B/I/U shortcuts. True when
    /// a press landed on the toggle or the bar, which the field must not also
    /// take as a press outside it.
    /// Apply formatting to the chat input.
    /// Time O(items * bytes + bytes^2), space O(bytes).
    bool editChatFormat(std::size_t maxBytes);
    /// Whether `point` is on the toggle or the open bar, as last painted.
    /// Check whether the formatting toolbar has the pointer.
    /// Time O(1), space O(1).
    bool chatFormatCaptures(Vec2 point) const;
    // Render the connection status.
    // Time O(bytes + T), space O(bytes + S) (including text() and drawTitleStatus()).
    void drawConnectionState(Canvas&, double time);
    // Render the session replacement notice.
    // Time O(bytes + pixels), space O(bytes + pixels).
    void drawSessionReplaced(Canvas&, double time);
    /// The red strip across the top of a live game whose socket has dropped.
    /// The world and the HUD keep drawing underneath, as the reference's do.
    /// Render the disconnect banner.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    void drawDisconnectBanner(Canvas&);
    /// The socket is down and the screen is carrying on without it: dropped,
    /// or being redialled. What puts the banner up.
    /// Check the connection lost.
    /// Time O(1), space O(1).
    bool connectionLost() const;
    /// Leaves the world for the title screen: what Continue and the exit
    /// button both do.
    /// Return to the title screen.
    /// Time O(n), space O(bytes).
    void leaveToTitle();
    /// leaveToTitle's own half: the screen, without telling the server --
    /// for a body the server has already taken out of the world.
    /// Return to the title screen.
    /// Time O(1), space O(1).
    void returnToTitle();

    /// Builds this frame's input from the keyboard and mouse and sends it.
    ///
    /// Nothing local acts on it: the flower's drawn position is the server's,
    /// eased (see client/interpolation.h). Producing one of these is the only
    /// thing the client does with a movement key.
    /// Check whether the admin cursor is equipped.
    /// Time O(items * bytes), space O(bytes).
    bool adminCursorEquipped() const;
    // Send the current controls to the server.
    // Time O(T), space O(S) (including adminCursorEquipped() and overTextLastFrame()).
    void sendInputFrame(double dt);

    /// Whether a text field is taking this frame's keystrokes -- the chat
    /// line, a login field, or a panel's own search/code box. While one is,
    /// a key is a character and nothing else: no movement, no hotkey.
    /// Check whether a control has keyboard focus.
    /// Time O(1), space O(1).
    bool keyboardCaptured() const;

    /// Whether this frame's press landed on the closed chat slot, which opens
    /// it. The keyboard shortcut is the other way in, and the only way there
    /// used to be -- which left the chat unreachable on a device with no
    /// keyboard to press Enter on.
    /// Check whether the player pressed the chat box.
    /// Time O(buttons), space O(1).
    bool pressedChatBox() const;
    /// Whether the `/` key was pressed this frame: it opens the chat line
    /// the way most games with a chat do.
    /// Check for the chat command shortcut.
    /// Time O(1), space O(1).
    bool chatSlashPressed() const;
    /// Opens the chat line with a single `/` already in the draft, caret
    /// after it -- ready to type a command. Used when `/` opened the line;
    /// the key's own typed character does not also land, because chat is
    /// closed on the frame that opens it and editChatLine() first runs the
    /// frame after, by when that character is gone.
    /// Open chat with a slash ready for a command.
    /// Time O(1), space O(1).
    void openChatWithSlash();
    // Open the chat on the Whisper tab, addressed to one player.
    // Time O(bytes), space O(bytes).
    void openWhisperTo(const std::string& name);

    /// Takes this frame's wheel for the transcript, and says whether it did.
    /// The wheel is the camera's zoom everywhere else, and reading back
    /// through the chat must not also pull the view in and out.
    /// Scroll through the chat history.
    /// Time O(buttons), space O(1).
    bool scrollChat();

    /// The caret and selection of the three places one can be. Exclusive by
    /// construction -- only one of the auth form, the chat line and the lobby
    /// name box holds the keyboard at a time -- so the auth form's four inputs
    /// share one, re-seated as the focus moves between them.
    ui::TextFieldState authField_;
    ui::TextFieldState nameField_;
    ui::TextFieldState chatField_;
    /// Where drawChatField last painted, so the pointer can be tracked against
    /// it on the frame that follows.
    Rect chatBox_{};
    /// Where the lobby name box last painted, for the same reason.
    Rect nameBox_{};
    /// The transcript and its input line as one box, for the press that
    /// closes the chat by landing anywhere else.
    Rect chatRegion_{};
    /// Just the transcript column, for the wheel that scrolls it back through
    /// older lines instead of zooming the camera behind it.
    Rect chatColumn_{};
    ui::ContextMenu contextMenu_;
    /// The petal type the open context menu was raised on, or kNoPetal.
    std::uint16_t contextPetal_ = kNoPetal;

    /// Text entry shared by the login fields and the chat box.
    ///
    /// `masked` pins the caret to the end and refuses to copy: a password box
    /// draws one bullet per BYTE, so a caret dragged into the middle of one
    /// would sit off its own glyph, and there is nothing worth selecting in a
    /// field that shows no text.
    /// Edit the text.
    /// Time O(events * bytes), space O(bytes).
    void editText(std::string& target, std::size_t maxLength, ui::TextFieldState& state,
                  bool masked = false);
    /// Resolves this frame's text drag, paints the highlight and runs the
    /// right-click menu. Last of everything: the runs it selects against are
    /// recorded as the panels paint, and its own card goes over them.
    /// Update the text selection.
    /// Time O(bytes + T), space O(bytes + S) (amortized).
    void updateTextSelection(Canvas&);

    /// Opens the profile of the player whose name in the chat was clicked, as
    /// `/profile` does. Every frame, on every screen that shows the chat.
    /// Time O(names + bytes), space O(bytes).
    void clickChatName();
    /// The auth form's field at `index`, or null when there is none there.
    /// Read a sign-in field.
    /// Time O(bytes), space O(bytes).
    std::string* authValue(int index);
    /// Moves the caret to another auth field, taking its contents whole.
    /// Focus a sign-in field.
    /// Time O(bytes), space O(bytes).
    void focusAuthField(int index);
    /// Sends one line through the chosen channel: as typed on Local, or as the
    /// channel's command elsewhere. A line that is already a command goes as
    /// typed whatever the channel.
    /// Send the current chat message.
    /// Time O(bytes + T), space O(bytes + S).
    void sendChatLine(const std::string& line);
    /// One frame of chat editing: typing, the slash-command list's keys, and
    /// send or cancel. Shared by the lobby and the game so the box behaves
    /// identically on both.
    /// Edit the current chat message.
    /// Time O(n + T), space O(bytes + S) (amortized).
    void editChatLine();

    /// Runs one of the auth form's actions. Named after the TypeScript form's
    /// `AuthAction`, and answering the same set of verbs it did.
    /// Submit the sign-in form.
    /// Time O(n), space O(bytes).
    void submitAuth(const std::string& action);
    /// Points the socket at whatever the Advanced Settings field says, if that
    /// is somewhere else. True when a reconnect has started, in which case the
    /// caller must wait for the handshake before asking the server anything.
    /// Retarget the server.
    /// Time O(n), space O(bytes).
    bool retargetServer();

    /// Joins with this client's viewport, spawn choice and flower name. One
    /// place, so the auto-login path and the Ready button cannot send
    /// different things.
    /// Does nothing while a join is already waiting for its answer.
    /// Enter the game from the lobby.
    /// Time O(bytes + frames), space O(bytes).
    void startGame();
    /// Off the lobby and into the world, on the frame the join is answered.
    /// Enter the game.
    /// Time O(loot + entities * samples), space O(1).
    void enterGame();

    /// Ends the session and goes back to the auth form: the server revokes the
    /// token, the client forgets the account, and the stored token on disk
    /// goes with it so a restart does not walk straight back in.
    /// Sign out of the current account.
    /// Time O(n), space O(bytes).
    void logout();
    /// The app's half of a logout, wherever it came from: off whatever screen
    /// this is and onto a blank login form, with the token file emptied. Sends
    /// nothing -- NetClient has already dealt with the server and the account.
    /// Show the logged out.
    /// Time O(1), space O(1).
    void showLoggedOut();
    /// The app's half of being replaced by a sign-in elsewhere: off whatever
    /// screen this is and onto the one offering to play here instead. The
    /// token is left alone, on disk and in NetClient -- it is still good, and
    /// it is what playing here resumes with.
    /// Show the session replaced.
    /// Time O(1), space O(1).
    void showSessionReplaced();

    // Load the session.
    // Time O(bytes), space O(bytes).
    void loadSession();
    // Save the session.
    // Time O(1), space O(1).
    void saveSession() const;

    /// Where the display switches, the zoom and the menu keys are remembered.
    /// Get the settings path.
    /// Time O(bytes), space O(bytes).
    std::string settingsPath() const;
    // Get the skin draft path.
    // Time O(bytes), space O(bytes).
    std::string skinDraftPath() const;

    /// A token read from disk at startup. Held rather than sent immediately:
    /// the socket is not up yet at load time, and the server refuses anything
    /// before it has answered the handshake.
    std::string storedToken_;

    /// One floating petal of the title backdrop. Position is the sprite's
    /// TOP-LEFT, as the browser build's was, so a petal enters and leaves the
    /// screen at the same moment it did there.
    struct TitlePetal {
        double x = 0;
        double y = 0;
        double speedX = 0;        ///< px per FRAME, not per second
        double size = 0;          ///< drawn diameter, in px
        double rotation = 0;      ///< degrees
        double rotationSpeed = 0; ///< degrees per frame, either sign
        std::uint16_t petal = 0;
    };

    AppConfig config_;
    Window window_;
    // Density for the terrain and minimap bitmaps while the window resizes.
    double cacheDensity_ = 0.0;
#ifdef __EMSCRIPTEN__
    double lastUiScale_ = 0.0;
    double lastScaleChange_ = 0.0;
#endif
    NetClient net_;
    Camera camera_;
    SpriteCache sprites_;
    /// The title backdrop, one document per biome, compiled on first use. The
    /// picker changes which one tiles behind the menu, exactly as choosing a
    /// biome does in the browser build.
    std::unordered_map<std::string, std::shared_ptr<SvgDocument>> titleBackgrounds_;
    // Get the title background.
    // Time O(bytes), space O(bytes) (expected).
    const SvgDocument* titleBackground(const std::string& backdrop);
    WorldRenderer renderer_;
    /// The map's annotation layer. The client reads the same bundle the server
    /// does, and needs only one thing from it: which biomes exist to be picked.
    /// Every staged map's ANNOTATION layer -- no tile grids, which arrive over
    /// the wire. Two things come out of it: the spawn picker's row, and the
    /// minimap's bands and teleporter dots for whichever map the flower is
    /// standing on.
    WorldMaps worldMaps_;
    /// Every place the picker can name, in load order. `default`, `pvp` and
    /// `maze` are synthesised at the front -- the first is "wherever the
    /// server puts me" and the other two are realms with no map file to draw
    /// a rectangle on -- and everything after them is a player spawn
    /// rectangle somebody drew. The picker files them under tabs by biome;
    /// see pickerTabs().
    std::vector<SpawnChoice> spawnChoices_;
    /// Which tab of the picker is open. Not persisted: it is derived from the
    /// saved spawn choice when the client starts and only changes by clicking,
    /// so the settings file keeps naming a door and never a row.
    std::string pickerTab_;
    bool trialPickerOpen_ = false;
    /// The monthly Eternal/Apex route is a second page, like Spiral Abyss's
    /// later challenge area, rather than four cells mixed into the permanent
    /// progression grid.
    bool trialRefreshingPicker_ = false;
    int selectedTrialFloor_ = 1;
    int trialRewardPreviewFloor_ = 0;
    int trialStartFloor_ = 0;
    /// The parked trial run (floor * 16 + chamber) the lobby last opened the
    /// picker for, so a run a restart stopped is offered once, not on every
    /// frame the lobby is up.
    int offeredParkedTrial_ = 0;
    bool adminTogglePending_ = false;
    bool adminToggleTarget_ = false;

    Screen screen_ = Screen::Connecting;
    double timeSeconds_ = 0;
    /// Frames in the last whole second, for the stats overlay.
    int framesPerSecond_ = 0;
    int frameCounter_ = 0;
    double fpsWindowStart_ = 0;
    /// The work a frame costs, averaged over the last whole second and rolled
    /// over beside the frame count. The raw per-frame value twitches far too
    /// much to read, which is why the reference averages it too.
    double frameTimeAvgMs_ = 0;
    double frameTimeAccum_ = 0;
    int frameTimeSamples_ = 0;

    /// The same measurement over the WHOLE run rather than the last second,
    /// which is what a --frames run reports on its way out. The rolling pair
    /// above is reset every second for the on-screen readout, so it cannot
    /// answer "was that build faster than this one" -- and the wall clock
    /// cannot either, because frameDelay caps the loop at 60Hz and hides every
    /// win below 16ms a frame.
    double runFrameAccum_ = 0;
    int runFrameSamples_ = 0;

    /// Per-layer render cost, averaged over the last whole second with that
    /// second's worst frame beside it. Both halves are wanted: the average is
    /// the steady cost, and the peak is the one-frame spike that a raw
    /// last-frame readout turns into unreadable flicker.
    struct SectionStats {
        double avgMillis = 0;
        double peakMillis = 0;
        double accumMillis = 0;
        double windowPeakMillis = 0;
    };
    SectionStats sectionMobs_, sectionItems_, sectionProjectiles_;
    /// The ground (terrain chunks, map elements, the rift), timed like the
    /// layers above, and what it did: see WorldRenderer::TerrainFrameStats.
    SectionStats sectionGround_;
    /// Over the last whole second: chunks baked, the most holes and straight-
    /// painted cells any one frame had, art pictures rasterised, and the
    /// longest gap between two frames (which is what a hitch feels like, GPU
    /// stalls included, where the timings only see our own code).
    int groundBakedPerSecond_ = 0, groundBakedAccum_ = 0;
    int groundHolesPeak_ = 0, groundHolesWindow_ = 0;
    int groundStraightPeak_ = 0, groundStraightWindow_ = 0;
    int artBakesPerSecond_ = 0, artBakesAccum_ = 0;
    std::size_t artBakesSeen_ = 0;
    double frameGapPeak_ = 0, frameGapWindow_ = 0;
    /// The slowest frame of the last ten seconds, held so a one-off hitch --
    /// the first antennae zoom -- can still be read after it has passed.
    /// Milliseconds the frame spent in each phase of App::frame.
    struct FramePhases {
        double net = 0, update = 0, world = 0, hud = 0, menus = 0, present = 0;
    };
    FramePhases framePhases_;
    struct WorstFrame {
        double gapMillis = 0, workMillis = 0, groundMillis = 0;
        int holes = 0, straightCells = 0, chunksBaked = 0, artBakes = 0, canvasOps = 0;
        double zoom = 0, atSeconds = -1e9;
        FramePhases phases;
        int entities = 0;
    };
    WorstFrame worstFrame_;
    int sectionItemCount_ = 0;
    /// What the browser charged for the frame's drawing calls, as against what
    /// the client spent producing them. Web only: it is measured around the
    /// one call that hands the batched op stream over, which the native build
    /// does not have. Without it a slow frame says nothing about WHERE it was
    /// slow -- the counters showed only the layers, and the layers only cover
    /// the part of a frame that is our own arithmetic.
    SectionStats sectionCanvas_;
    int canvasOpsPerFrame_ = 0;
    int canvasBatchesPerFrame_ = 0;
    int canvasOpAccum_ = 0;
    int canvasOpsLast_ = 0;
    int canvasBatchAccum_ = 0;
    /// Drawing calls per frame, split by the part of the frame that made them:
    /// the world, the HUD, the panels, and everything else. The frame time is
    /// very nearly a constant times the op count (the browser charges about a
    /// sixth of a microsecond each), so this is the number to look at when a
    /// frame is too slow -- it says WHICH code to make quieter.
    enum class OpPhase { World, Hud, Panels, Other, Count };
    std::array<int, static_cast<std::size_t>(OpPhase::Count)> canvasPhaseOps_{};
    std::array<int, static_cast<std::size_t>(OpPhase::Count)> canvasPhaseAccum_{};
    int canvasPhaseMark_ = 0;
    int menuStripOps_ = 0, menuBarOps_ = 0, menuPanelOps_ = 0;
    std::array<int, kCanvasOpCodes> canvasTypeAccum_{};
    /// What the debug panel's Profiling tab reads. Rebuilt every frame from
    /// figures that roll over once a second.
    ProfilingStats profiling_;
    int menuStripAccum_ = 0, menuBarAccum_ = 0, menuPanelAccum_ = 0;
    /// Charges everything emitted since the last mark to `phase`.
    /// Mark the phase operations.
    /// Time O(1), space O(1).
    void markPhaseOps(OpPhase phase);

    /// When the next heartbeat ping is due. The reference sends one a second
    /// for as long as the socket is up, and the round trip it measures is the
    /// only thing the Ping readout and the connection-quality band have to go
    /// on -- without it both are permanently "--".
    double nextPingSeconds_ = 0;
    /// When the next ProfileCheck is due (net::kProfileCheckMillis).
    double nextProfileCheckSeconds_ = 0;

    /// Wire bytes in the last whole second, and the heaviest opcodes in it.
    /// Sampled on the same once-a-second boundary the frame counter rolls on,
    /// because both are reported as per-second figures.
    std::uint32_t incomingBytesPerSecond_ = 0;
    std::uint32_t outgoingBytesPerSecond_ = 0;
    std::vector<NetClient::WireEvent> topWireEvents_;

    // -- title backdrop ------------------------------------------------------
    /// The backdrop's own clock, advanced a fixed step per RENDERED frame. The
    /// browser build does the same; using wall time instead would make the
    /// scroll and the petals run at different speeds on a machine that cannot
    /// hold sixty frames, which is exactly the machine where it would show.
    double titleBackgroundTime_ = 0;
    std::vector<TitlePetal> titlePetals_;
    /// Petal types the backdrop may show: everything that is not an admin
    /// petal and not an egg, which is the browser build's filter.
    std::vector<std::uint16_t> titlePetalTypes_;
    Rng titleRng_{0x5DEECE66Dull};
    /// The star of the daily-login card, one document per fill colour. Built
    /// on demand, because the colour depends on the streak.
    std::unordered_map<std::uint32_t, std::shared_ptr<SvgDocument>> streakStars_;
    // Get the streak star.
    // Time O(bytes), space O(bytes) (expected).
    const SvgDocument* streakStar(std::uint32_t fill);
    /// When the streak card first had a state to draw, which is what its
    /// post-claim wobble is measured from. Negative until then.
    double streakSeenAt_ = -1;
    /// The title XP gauge's fill as drawn, easing after the profile's, and the
    /// level it belongs to. A different level starts the fill over from empty
    /// rather than sliding back down from where the last one left off.
    double titleXpShown_ = 0;
    int titleXpLevel_ = 0;

    // -- login form --------------------------------------------------------
    std::string usernameField_;
    std::string passwordField_;
    std::string confirmPasswordField_;
    /// The endpoint the Advanced Settings drawer edits, as "host" or
    /// "host:port". Seeded from the command line and applied on the next
    /// login, register or guest attempt.
    std::string serverField_;
    /// Which field has the caret: -1 for none, then username, password,
    /// confirmation (registering only) and the server endpoint. Nothing is
    /// focused until the player clicks, so the form opens showing both
    /// placeholders rather than a caret.
    int focusedField_ = -1;
    bool registering_ = false;
    bool advancedOpen_ = false;
    std::string loginMessage_;

    /// Which control the pointer went down on, by the browser build's own
    /// button ids. Latched at press: a press that began somewhere else must
    /// not light a button the pointer is merely dragged across.
    std::string pressedControl_;
    /// An auth action waiting for a reconnect to finish.
    std::string pendingAuth_;
    /// When the sign-in this client sent on its own -- a stored token's resume,
    /// or a first visit's guest account -- went out, or negative while none is
    /// waiting. The form stays hidden behind a status line for as long as it
    /// waits, so a player who is about to be signed in never sees a login
    /// form flash up and vanish. See authInFlight().
    double autoAuthSentAt_ = -1;
    /// True while that sign-in is still worth waiting for: sent, unanswered,
    /// on a socket that is still up, and not past kAutoAuthPatienceSeconds.
    /// Check whether a sign-in request is pending.
    /// Time O(1), space O(1).
    bool authInFlight() const;

    // -- lobby ---------------------------------------------------------------
    /// The flower's name, as typed in the field beside Ready. Remembered
    /// between runs beside the session token, which is where the browser build
    /// keeps it too (localStorage, not the account).
    std::string playerName_;
    /// When the join now waiting for its answer went out, which is what the
    /// loading screen's give-up is measured from. See NetClient::joinPending.
    double joinStartedSeconds_ = 0;

    /// Scripted-login progress. A screenshot or smoke run has no one to type,
    /// so it registers, and falls back to logging in when the name is taken.
    enum class AutoLogin : std::uint8_t { Idle, Registering, LoggingIn, Done, Failed };
    AutoLogin autoLogin_ = AutoLogin::Idle;

    // -- chat --------------------------------------------------------------
    bool chatOpen_ = false;
    std::string chatDraft_;
    /// Which row of the slash-command list is highlighted, or -1 when the list
    /// is not up. Reset to 0 every time the list opens, as the reference's is.
    int chatSuggestion_ = -1;
    /// Lines this player has sent, oldest first, for Up/Down to walk back
    /// through (kChatHistoryLines at most, this session only).
    std::vector<std::string> chatHistory_;
    /// Which of chatHistory_ the line is showing, or -1 when it is the
    /// player's own draft.
    int chatHistoryAt_ = -1;
    /// The draft that was in the line when Up first reached into the history,
    /// put back when Down walks past the newest line.
    std::string chatHistoryDraft_;
    /// How far the transcript is scrolled back, in pixels off its bottom. Zero
    /// is the resting state: newest line just above the input slot.
    double chatScroll_ = 0;
    /// Wrapped lines for the part of the transcript we walked last frame.
    struct ChatTranscript;
    std::shared_ptr<ChatTranscript> chatTranscript_;
    /// The last line count drawChat saw, so a line that ARRIVES can put the
    /// box back at the bottom -- which is what the reference's
    /// `scrollTop = scrollHeight` on every message does.
    std::uint64_t chatSeenSeq_ = 0;
    /// Hit-test the buttons the last frame actually drew, even if new chat
    /// has arrived since. Confirmation follows the message when it moves.
    struct ChatDeleteButton {
        Rect bounds;
        std::uint64_t messageId;
    };
    std::vector<ChatDeleteButton> chatDeleteButtons_;
    /// Players' names as last painted in the chat. A click on one opens
    /// that player's profile, as `/profile` and a leaderboard row do.
    struct ChatNameHit {
        Rect bounds;
        std::string name;
    };
    std::vector<ChatNameHit> chatNameHits_;
    /// The name a press landed on, and where: a drag from it selects text.
    std::string chatNamePressed_;
    Vec2 chatNamePressedAt_;
    std::uint64_t chatDeletePending_ = 0;
    double chatDeleteUntil_ = 0;
    /// The channel strip as last painted -- each whole tab, and the checkbox
    /// inside it -- for the input pass, which runs before the draw. Empty
    /// while the strip is not up.
    std::array<Rect, 6> chatTabs_{};
    std::array<Rect, 6> chatTabChecks_{};
    /// The tab Enter sends to: Local, Global, Squad, Guild, Whisper, or Admin.
    /// Admin sends through /admin announce and requires a full admin account.
    int chatSendTab_ = 0;
    /// The format bar. Its toggle sits right of the open line; the bar,
    /// while up, along the bottom of the chat box over it. Rects are as last
    /// painted, for the input pass, and empty while not drawn.
    bool chatFormatOpen_ = false;
    Rect chatFormatToggle_{};
    Rect chatFormatPanel_{};
    /// Bold, Italic, Underline, Code, Blink, Image, Clear.
    std::array<Rect, 7> chatFormatChips_{};
    std::array<Rect, 8> chatFormatSwatches_{};

    // -- death ---------------------------------------------------------------
    /// Whether the card is up. Raised when the server says the body is gone,
    /// and lowered by Close, by a yggdrasil putting the body back, or by
    /// leaving for the title screen. Close is the only one of the three that
    /// leaves the player dead: the card slides away, the world's dim fades out
    /// with it, and the HUD and the minimap keep drawing.
    bool deathCardVisible_ = true;
    /// How far the card has slid down into place, 0 to 1. The reference's
    /// container animation, which translates the whole stack down from above
    /// the screen and eases it back up again when the card goes away.
    double deathCardSlide_ = 0.0;
    /// The squad invite card's slide in from the left edge: 0 off screen, 1
    /// in place, slowing as it arrives. Started when a new
    /// invite -- one with an expiry not seen before -- first shows.
    double squadInviteSlide_ = 0.0;
    /// The Checkpoints card is open under the minimap.
    bool checkpointsOpen_ = false;
    /// The list has been asked for since the flower last came into an
    /// endless realm.
    bool checkpointsAsked_ = false;
    /// A teleport was asked for and the answer to it has not come: the card
    /// closes when it lands. The answer is the first with a revision past this.
    bool checkpointsAwaitTeleport_ = false;
    std::uint32_t checkpointsAwaitRevision_ = 0;
    /// When it was asked for, on renderClockMillis(): a request the server's
    /// rate limit dropped is answered never, and the Go buttons come back.
    double checkpointsAwaitSince_ = 0.0;
    /// The Infinite's fullscreen map. The view is the world point at the
    /// middle of the map and its zoom, in screen units per world unit.
    bool worldMapOpen_ = false;
    Vec2 worldMapCentre_{0.0, 0.0};
    double worldMapScale_ = 0.0;
    bool worldMapDragging_ = false;
    /// A press closed the map and is still held: it is not a swing.
    bool worldMapHoldsPointer_ = false;
    Vec2 worldMapDragFrom_{0.0, 0.0};
    Vec2 worldMapDragCentre_{0.0, 0.0};
    /// When the discovered areas were last asked for, on renderClockMillis().
    double worldMapAskedAt_ = -1e9;
    /// The zones some discovered-areas answer has covered since the realm's
    /// state was last reset: their areas are known discovered or not. The
    /// rest are drawn black, as not loaded yet. The generation moves on every change.
    std::unordered_set<std::uint64_t> worldMapAnswered_;
    int worldMapAnsweredRect_[4] = {0, 0, -1, -1}; ///< the answer last noted
    std::uint32_t worldMapAnsweredGeneration_ = 0;
    /// The areas of every zone the map has baked, by zone, for the endless
    /// map named by worldMapZonesOf_. Built from the realm's seed (the server
    /// sends only which are discovered) and kept while the map is used.
    std::unordered_map<std::uint64_t, std::vector<GeneratedSection>> worldMapZones_;
    std::string worldMapZonesOf_;
    /// A block of kWorldMapTileZones x kWorldMapTileZones zones, drawn as one
    /// path per colour: its areas' outlines in tiles from the block's
    /// top-left corner, so the floats stay exact however far out it lies, and
    /// the browser keeps each path from one frame to the next.
    struct WorldMapTile {
        int zonesBaked = -1;            ///< of its zones, when last built
        std::size_t discoveredSeen = 0; ///< discovered keys known then
        std::uint32_t answeredSeen = 0; ///< worldMapAnsweredGeneration_ then
        std::vector<std::pair<std::uint32_t, Path2D>> fills;
        Path2D outlines;
        struct Label {
            Vec2 at; ///< world
            std::string name;
            int tier = 0;
        };
        std::vector<Label> labels; ///< discovered areas only
    };
    std::unordered_map<std::uint64_t, WorldMapTile> worldMapTiles_;
    /// The ground under the areas: per block, a picture a pixel a tile
    /// (kWorldMapTileZones * kSectionZoneTiles square), painted a zone at a
    /// time from the generator's cells in the colours of the tiles' art, and
    /// which of its zones are painted (bit i + j * kWorldMapTileZones).
    struct WorldMapGround {
        std::unique_ptr<Canvas> picture;
        std::uint64_t painted = 0;
        /// The frame it was last drawn on (worldMapFrame_), for letting go of
        /// the ones off the map.
        std::uint64_t drawnOn = 0;
    };
    std::unordered_map<std::uint64_t, WorldMapGround> worldMapGround_;
    std::uint64_t worldMapFrame_ = 0;
    /// One discovery being celebrated on the fullscreen map: the burst goes
    /// off over the area's label the first time the map shows it, and its
    /// outline glows for a moment after.
    struct DiscoveryCelebration {
        std::uint64_t key = 0;
        bool burst = false;
        double burstAt = 0.0; ///< renderClockMillis() of the burst
        Vec2 label{0.0, 0.0}; ///< world
        SlotMotion fx;
    };
    std::vector<DiscoveryCelebration> worldMapCelebrations_;
    double worldMapFxClock_ = -1.0;
    /// The minimap caption's: its grains, and when its pop started.
    SlotMotion captionFx_;
    double captionPopAt_ = -1e9;
    double captionFxClock_ = -1.0;
    double squadInviteShownAt_ = 0.0;
    std::int64_t squadInviteSeen_ = 0;
    /// The trial HUD's "Start Room" button as last drawn, empty when the run
    /// is not waiting in Preparing. The click is tested against the same box.
    Rect trialStartButton_{};
    /// F10 in the game: draw the world alone -- no HUD, minimap, chat, strip,
    /// loadout bar or panels -- for filming. Only the death card and the
    /// disconnect banner still show. Cleared on leaving the game.
    bool hudHidden_ = false;
    // Keep loot in display order so the death card can draw just the visible rows.
    struct LootOrder {
        // Compare two loot entries for display.
        // Time O(bytes), space O(1).
        bool operator()(const BoostView::Stack& a, const BoostView::Stack& b) const;
    };
    std::map<BoostView::Stack, std::uint32_t, LootOrder> runLoot_;

    // -- HUD -----------------------------------------------------------------
    /// When invulnerability last ended, in app seconds; negative before the
    /// first time it does. The health bar fades from the invulnerable colour
    /// back to green over half a second from here.
    double invulEndedAt_ = -1;
    bool wasInvulnerable_ = false;
    /// The low-health vignette's strength, eased toward lowHealthTarget() so a
    /// single hit or heal fades it rather than switching it.
    double lowHealthVignette_ = 0.0;
    /// How far the frame is slid up to keep the focused text field clear of
    /// the on-screen keyboard, in design units, eased. See frame().
    double keyboardLift_ = 0.0;
    /// Its falloff, one alpha byte per pixel, baked once per surface size --
    /// the shape never changes, only how strongly it is laid on. Native lays
    /// it straight onto the device pixels (Canvas::darkenDevice); the browser
    /// gets it as one small bitmap to stretch (vignetteBitmap_).
    std::vector<std::uint8_t> vignetteMask_;
    int vignetteWidth_ = 0;
    int vignetteHeight_ = 0;
    std::unique_ptr<Canvas> vignetteBitmap_;
    /// A dark map's lights, florr's light table: one per entity, eased in
    /// and out (see client/render/darkness.h). Emptied on a realm change.
    DarkMap darkMap_;
    std::vector<LightSource> lightSources_;
    std::vector<LightDisc> lightDiscs_;
    Realm darkRealm_ = Realm::Overworld;
    /// This frame's map is dark, and its dark's floor colour.
    bool darkFrame_ = false;
    Color darkFloor_;
    /// Which announcement the banner last saw arrive, and when, on this
    /// app's clock. See drawAdminAnnouncement.
    std::uint32_t announcementSeen_ = 0;
    double announcementShownAt_ = -1.0;
    std::uint32_t universalAnnouncementSeen_ = 0;
    double universalAnnouncementShownAt_ = -1.0;

    /// The minimap's baked static layer and the map it was baked for, once
    /// without the ALT spawn bands and once with them. Rebuilt only when that
    /// map changes -- it fills the whole of the map's collision geometry,
    /// which is thousands of paths and does not belong in a frame. Both are
    /// built together so ALT only picks one: rebaking on the key flip was a
    /// frame-long hitch every time ALT went down or came up.
    std::unique_ptr<Canvas> minimapStatic_;
    std::unique_ptr<Canvas> minimapStaticGlow_;
    /// The endless realm's bake, one chunk to a pair of bitmaps. Baking the
    /// window round the flower whole -- nine chunks of wall geometry -- cost a
    /// frame of a quarter-second on joining and again at every chunk border;
    /// a chunk at a time, at most one a frame and the nearest first, ahead of
    /// the flower, costs a fraction of a frame and never the whole window.
    struct EndlessMinimapChunk {
        std::unique_ptr<Canvas> plain, glow;
    };
    std::unordered_map<std::uint64_t, EndlessMinimapChunk> endlessMinimap_;
    Realm endlessMinimapRealm_ = Realm::Overworld;
    double endlessMinimapDensity_ = 0.0;
    /// The frame the last chunk was baked in, for the one-a-frame budget.
    std::uint64_t endlessMinimapBakedFrame_ = 0;
    std::uint64_t minimapFrame_ = 0;
    /// Which map the bake is of: the realm, and the dimensions of the grid
    /// that realm is holding. Two maps are never the same realm, and the
    /// dimensions are what notice the wire grid arriving after the join --
    /// before it lands the realm has no map and the bake would be of nothing.
    Realm minimapRealm_ = Realm::Overworld;
    int minimapCols_ = -1;
    int minimapRows_ = -1;
    /// The canvas pixels per design unit the bake was rasterised at. Part of
    /// the key: a bitmap baked for a 1x display and shown on a Retina one is
    /// the single blocky rectangle on an otherwise crisp screen.
    double minimapDensity_ = 0.0;

    /// The maze minimap's bake, keyed on the day it was built for and the
    /// density it was rasterised at, for the same reasons as the world one.
    std::unique_ptr<Canvas> mazeMinimapStatic_;
    std::int64_t mazeMinimapDay_ = 0;
    double mazeMinimapDensity_ = 0.0;

    // -- scene wipe ----------------------------------------------------------
    /// The iris that covers a scene change. `Covered` holds the outgoing frame
    /// whole until the incoming scene has something to show; `Wiping` opens or
    /// closes the hole at gardn's transition_circle rate (gardnIrisStep).
    struct SceneWipe {
        enum class Phase : std::uint8_t { Idle, Covered, Wiping };
        Phase phase = Phase::Idle;
        /// True going INTO the game: the hole grows and the live title screen
        /// is what is left outside it. False going back to the title, where the
        /// still shrinks to a point instead.
        bool holeGrows = false;
        double phaseStartSeconds = 0;
        /// gardn's transition_circle, in design units, and the clock it was
        /// last stepped at.
        double radius = 0;
        double lastSeconds = 0;
        /// A frozen copy of the outgoing world, going back to the title only
        /// (going in, the title outside the hole is drawn live). Null means
        /// the copy failed, in
        /// which case the wipe falls through black exactly as the reference's
        /// snapshot-less path does.
        std::unique_ptr<Canvas> snapshot;
    };
    SceneWipe wipe_;
    // Start the scene wipe.
    // Time O(1), space O(1).
    void beginSceneWipe(bool toGame);
    // Render the scene wipe.
    // Time O(T), space O(S) (including drawTitleBackground() and drawLoading()).
    void drawSceneWipe(Canvas&);
    /// True once the incoming scene has something worth revealing.
    /// Check whether the next scene is ready.
    /// Time O(1), space O(1).
    bool wipeReadyToReveal() const;
    /// A copy of what the window shows, in backing-store pixels, for a wipe to
    /// hold up. Taken before anything has painted this frame, it is the last
    /// frame whole. Null when the window has no pixels yet.
    /// Get the snapshot window.
    /// Time O(1), space O(1).
    std::unique_ptr<Canvas> snapshotWindow();
#ifdef __EMSCRIPTEN__
    /// Drops every picture kept on a canvas, for when the page has lost them
    /// (canvasCheckContexts). What holds one on to a Canvas between frames goes
    /// here, or it comes back blank after a GPU crash and stays that way.
    /// Release the cached canvases.
    /// Time O(1), space O(1).
    void dropCanvasCaches();
#endif

    // -- teleport iris -------------------------------------------------------
    /// The wipe a teleport plays, as the reference's iris-transition.ts did:
    /// the frame from before the jump shrinks to a point in black, then the
    /// world at the far end opens back out of it, each way at gardn's
    /// transition_circle rate (gardnIrisStep). Kept apart from the scene wipe as the reference kept the two
    /// apart: this one never changes screens, and the scene wipe never shows
    /// black.
    struct TeleportIris {
        enum class Phase : std::uint8_t { Idle, Closing, Opening };
        Phase phase = Phase::Idle;
        /// gardn's transition_circle, in design units, and the clock it was
        /// last stepped at.
        double radius = 0;
        double lastSeconds = 0;
        /// The frame from before the jump. Null means the copy failed, and the
        /// closing iris shows the live world inside it instead, as the
        /// reference's does without a screenshot.
        std::unique_ptr<Canvas> snapshot;
    };
    TeleportIris teleportIris_;

    // -- boot fade -----------------------------------------------------------
    /// The game fades in out of black once it has loaded: the page's own
    /// Loading... sits on black until the first frame, and from that frame a
    /// black cover thins out exponentially over kBootFadeSeconds.
    /// Negative until the first frame stamps it.
    double bootFadeStartSeconds_ = -1;
    // Render the boot fade.
    // Time O(1), space O(1).
    void drawBootFade(Canvas&);
    // Start the teleport iris.
    // Time O(1), space O(1).
    /// Whether the page has been told the game drew its first frame.
    bool firstFrameShown_ = false;
    void beginTeleportIris();
    // Render the teleport iris.
    // Time O(1), space O(1).
    void drawTeleportIris(Canvas&);

    // -- menus ---------------------------------------------------------------
    /// Owns every panel, the menu bar, the loadout strip and what is being
    /// dragged between them. The app's only job is to say when it may run and
    /// to stop feeding the game input it has taken.
    MenuSystem menus_;

    // -- tutorial ------------------------------------------------------------
    /// The onboarding card, which lives and dies with a game exactly as the
    /// browser's does -- it is built by Game and destroyed with it.
    ui::Tutorial tutorial_;

    // -- touch ---------------------------------------------------------------
    /// The on-screen stick and its two buttons. Drawn and answered only in a
    /// game: there is nothing on the title screen a thumb cannot already reach
    /// through the mirrored pointer (see Window's touch section).
    ui::MobileControls mobile_;
    ui::TouchCursor adminTouch_;
    /// What the display said about its pointer when the window opened. Asked
    /// once: it is a media query, and the answer does not change under a
    /// running page in any way that matters.
    bool coarsePointer_ = false;
    /// The GPU Acceleration setting as last handed to Window::setAccelerated.
    /// Handed over only when it changes: a page whose WebGL fails stays on the
    /// 2D canvas, and asking again every frame would swap its element every
    /// frame. It also leaves `?canvas-gpu=1` in force until the box is ticked
    /// and unticked.
    bool gpuAccelerationApplied_ = false;
    /// Whether the touch controls are up this frame: the setting, resolved
    /// against the device, and a game with no panel standing over them.
    /// Touch the controls visible.
    /// Time O(1), space O(1).
    bool touchControlsVisible() const;
    /// Whether this device plays by touch, whatever screen or panel is up.
    /// Touch the controls wanted.
    /// Time O(1), space O(1).
    bool touchControlsWanted() const;
    /// Publishes where this frame's text fields are, so a touch landing on one
    /// can raise the on-screen keyboard from inside its own gesture. See
    /// Window::setSoftKeyboardRegions.
    /// Publish the keyboard regions.
    /// Time O(items + regions), space O(regions + items) (amortized).
    void publishKeyboardRegions();

    // -- input -------------------------------------------------------------
    /// The last aim this client sent. Read only on touch: a centred stick has
    /// no direction to give, and the alternative -- the pointer, which on a
    /// phone is wherever the last tap landed -- would swing the petals at it.
    double lastAimAngle_ = 0;
    /// The pointer's distance that went with it, held by the same rule.
    std::uint16_t lastAimDistance_ = 0;
    std::uint32_t inputSequence_ = 0;
    /// Accumulates real time so input is produced at the simulation rate rather
    /// than once per rendered frame -- a 144 Hz client must not send (and be
    /// simulated for) six times what a 25 Hz one does.
    double inputAccumulator_ = 0;

    bool running_ = false;
    /// Frames drawn since start, for --frames. A step() counter rather than a
    /// local, because the loop is no longer necessarily this object's.
    int framesDrawn_ = 0;
};

} // namespace flix
