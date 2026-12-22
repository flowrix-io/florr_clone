// The game client.
//
// Every frame is described through cpp_canvas. The desktop build consumes
// those calls with its software canvas and presents through SDL; Emscripten
// forwards them to the page's native Canvas2D contexts, including text,
// offscreen blits and post-process compositing. The browser build never owns a
// Wasm software framebuffer.
//
// The two builds differ in who owns the frame loop. Natively this program
// does, in App::run(). In the browser the event loop belongs to the page, so
// App::step() is registered as a requestAnimationFrame callback instead;
// returning from main() there is normal and must not tear the runtime down,
// which is what -sEXIT_RUNTIME=0 in the emscripten link flags is for.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "client/app.h"
#include "shared/core/text.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

#include "client/web/after_paint.h"
#include "client/web/boot.h"
#include "client/web/persist.h"
#endif

namespace {

#ifdef __EMSCRIPTEN__
/// The running app, so the page's unload handler can reach it. main() has
/// returned by the time that fires, and a capture-less lambda is what the
/// handler takes.
flix::App* g_app = nullptr;

/// The name the session file is stored under. App appends "-settings" and
/// "-skin-draft" to the path, so those files' names follow from it.
constexpr const char* kSessionName = "session";
#endif

// Print command-line help.
// Time O(bytes), space O(1).
void usage(const char* program) {
    std::printf("usage: %s [options]\n"
                "  --host <address>   server to connect to (default 127.0.0.1)\n"
                "  --port <number>    server port (default 2096)\n"
                "  --data <dir>       the staged content: mobs.json, petals.json,\n"
                "                     mob_drops.json, the maps and the font (default data)\n"
                "  --width <px>       window width (default 1280)\n"
                "  --height <px>      window height (default 720)\n"
                "  --user <name>      log in (or register) automatically\n"
                "  --password <pw>    password for --user\n"
                "  --frames <n>       render n frames then exit\n"
                "  --screenshot <f>   write the last frame to f as a PPM\n"
                "  --menu <name>      open a menu on startup: inventory, craft, talents,\n"
                "                     mobgallery, shop, skins, leaderboard, settings, or\n"
                "                     admin (the dashboard, for an admin account)\n"
                "  --lobby            log in but stay on the title screen\n"
                "  --trial-picker <permanent|refreshing>\n"
                "                     open that Trial Grounds page after login\n"
                "  --spawn <where>    where to join: a spawn-point id from the picker\n"
                "                     (garden, ...), or pvp / maze. A door a map marks\n"
                "                     not pickable needs an admin account; anyone else\n"
                "                     starts at the default\n"
                "  --prestige         join that door's prestige twin (needs the\n"
                "                     Prestige talent)\n"
                "  --login            ignore any stored session and show the login form\n"
                "  --dead             join, then show the death card straight away\n"
                "  --world-map        join, then open the Infinite's fullscreen map\n"
                "                     (with --spawn infinite)\n"
                "  --tutorial         join with the onboarding tutorial card up\n"
                "  --stats            show the frame/ping/position counters\n"
                "  --mobile           force the touch controls up, whatever the\n"
                "                     settings file and the device say\n"
                "  --chat <line>      seed a transcript line (repeatable); markup is\n"
                "                     parsed exactly as a server line's would be\n"
                "  --chat-as <channel> <author> <line>\n"
                "                     the same on a channel: local, global, squad,\n"
                "                     guild, whisper, whisper-sent or system; author -\n"
                "                     for none\n"
                "  --chat-open        start with the chat line open\n"
                "  --chat-draft <t>   ...holding this draft\n"
                "  --chat-format      ...with the format bar up\n",
                program);
}

#ifdef __EMSCRIPTEN__
/// The rest of main()'s work, run once the loader has been painted.
/// Start the game client.
/// Time O(contentBytes + T), space O(contentBytes + S) (including app startup).
void startClient(const flix::AppConfig& config) {
    std::string error;
    if (!g_app->start(config, error)) {
        std::fprintf(stderr, "could not start: %s\n", error.c_str());
        // No frame is coming, so the page stops waiting for one
        // (shell.html, flixFirstFrame) rather than saying "Loading..." forever.
        EM_ASM({ if (Module.flixFirstFrame) Module.flixFirstFrame(); });
        return;
    }

    // The native client saves from run(), on its way out. A tab has no way
    // out, so the page's own teardown is what stands in for it.
    // Save the client state when the page closes.
    // Callback time O(1), space O(1).
    flix::web::onPageHide([] {
        if (g_app) g_app->persist();
    });
    emscripten_set_main_loop_arg(
        // Run one browser frame.
        // Callback time O(1), space O(1).
        [](void* handle) {
            auto* running = static_cast<flix::App*>(handle);
            if (running->step()) return;
            running->shutdown();
            emscripten_cancel_main_loop();
        },
        g_app,
        // 0: driven by requestAnimationFrame, which is the browser's own
        // vsync. A fixed rate here would fight it.
        0,
        // 0: do not simulate an infinite loop by unwinding the stack. main()
        // has nothing left to do, so there is nothing to preserve.
        0);
}
#endif

} // namespace

// Start the game client.
// Time O(setup + frames * frameCost), space O(state) (over the session).
int main(int argc, char** argv) {
    flix::AppConfig config;
#ifdef __EMSCRIPTEN__
    /// The server the page dials, when it is not the page's own (shell.html).
    std::string sessionScope;
#endif

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        // Read the next value.
        // Callback time O(bytes), space O(1).
        const auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--host")
            config.host = next("--host");
        else if (arg == "--port")
            config.port = static_cast<std::uint16_t>(std::atoi(next("--port")));
        else if (arg == "--data")
            config.dataDir = next("--data");
        else if (arg == "--width")
            config.windowWidth = std::atoi(next("--width"));
        else if (arg == "--height")
            config.windowHeight = std::atoi(next("--height"));
        else if (arg == "--screenshot")
            config.screenshotPath = next("--screenshot");
        else if (arg == "--frames")
            config.screenshotAfterFrames = std::atoi(next("--frames"));
        else if (arg == "--menu") {
            // Matched against the menu's own label, lowercased and with the
            // spaces taken out, so "mobgallery" reaches "Mob Gallery" without
            // a second table of names to keep in step with the first.
            // Get the slug.
            // Callback time O(bytes), space O(bytes).
            const auto slug = [](const std::string& text) {
                std::string out;
                for (const char c : flix::lowerCase(text)) {
                    if (c != ' ') out += c;
                }
                return out;
            };
            const std::string name = slug(next("--menu"));
            for (int id = 1; id < flix::kMenuCount; ++id) {
                if (slug(flix::menuLabel(static_cast<flix::MenuId>(id))) == name) {
                    config.autoMenu = static_cast<flix::MenuId>(id);
                }
            }
            if (config.autoMenu == flix::MenuId::None) {
                std::fprintf(stderr, "unknown menu: %s\n", name.c_str());
                return 2;
            }
        } else if (arg == "--lobby")
            config.autoJoin = false;
        else if (arg == "--trial-picker") {
            const std::string page = next("--trial-picker");
            if (page == "permanent")
                config.autoTrialPickerPage = 1;
            else if (page == "refreshing")
                config.autoTrialPickerPage = 2;
            else {
                std::fprintf(stderr, "unknown Trial Grounds page: %s\n", page.c_str());
                return 2;
            }
        } else if (arg == "--spawn")
            config.autoSpawn = next("--spawn");
        else if (arg == "--prestige")
            config.autoPrestige = true;
        else if (arg == "--login")
            config.forceLogin = true;
        else if (arg == "--dead")
            config.autoDead = true;
        else if (arg == "--world-map")
            config.autoWorldMap = true;
        else if (arg == "--tutorial")
            config.autoTutorial = true;
        else if (arg == "--stats")
            config.showStats = true;
        else if (arg == "--mobile")
            config.forceTouchControls = true;
        else if (arg == "--chat")
            config.seedChat.push_back(next("--chat"));
        else if (arg == "--chat-as") {
            const std::string channel = next("--chat-as");
            flix::AppConfig::ChannelLine line;
            if (channel == "local")
                line.channel = flix::net::ChatChannel::Local;
            else if (channel == "global")
                line.channel = flix::net::ChatChannel::Global;
            else if (channel == "squad")
                line.channel = flix::net::ChatChannel::Squad;
            else if (channel == "guild")
                line.channel = flix::net::ChatChannel::Guild;
            else if (channel == "whisper")
                line.channel = flix::net::ChatChannel::Whisper;
            else if (channel == "whisper-sent")
                line.channel = flix::net::ChatChannel::WhisperSent;
            else if (channel != "system") {
                std::fprintf(stderr, "unknown chat channel: %s\n", channel.c_str());
                return 2;
            }
            line.author = next("--chat-as");
            if (line.author == "-") line.author.clear();
            line.text = next("--chat-as");
            config.seedChannelChat.push_back(std::move(line));
        } else if (arg == "--chat-open")
            config.autoChatOpen = true;
        else if (arg == "--chat-format") {
            config.autoChatOpen = true;
            config.autoChatFormat = true;
        } else if (arg == "--chat-draft") {
            config.autoChatOpen = true;
            config.autoChatDraft = next("--chat-draft");
        } else if (arg == "--user")
            config.autoUsername = next("--user");
        else if (arg == "--password")
            config.autoPassword = next("--password");
#ifdef __EMSCRIPTEN__
        else if (arg == "--session-scope")
            sessionScope = next("--session-scope");
#endif
        else if (arg == "--help" || arg == "-h") {
            usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
            usage(argv[0]);
            return 2;
        }
    }

#ifdef __EMSCRIPTEN__
    // Before start(), which reads both files. MEMFS is gone the moment the tab
    // is, so the settings and the session token are moved onto storage the
    // browser keeps; everything else the client reads is embedded and
    // read-only, and stays in memory where it belongs. The boot script the
    // asset browser names for the next load is kept there too, because the
    // page has to read it before there is any wasm (client/web/boot.h).
    //
    // A token is only ever presented to the server that issued it. A page
    // dialling a server other than its own keeps that server's session (and
    // its settings, which follow the session's name) under a name of its own;
    // the page's own server keeps the plain name every stored session already
    // has, so nobody's sign-in moves.
    std::string sessionName = kSessionName;
    if (!sessionScope.empty()) {
        sessionName += "-";
        for (const char c : sessionScope) {
            const bool safe =
                (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':';
            sessionName += safe ? c : '_';
        }
    }
    if (flix::web::mountStorage({sessionName, sessionName + "-settings", sessionName + "-skin-draft",
                                 flix::web::kBootPathName, flix::web::kBootScriptName})) {
        config.sessionFile = std::string(flix::web::kStorageDirectory) + "/" + sessionName;
    }

#ifndef FLIX_DEV_BUILD
    // Production only: the release build is what dist/ ships and prod serves.
    // A compile definition rather than a page switch, so no URL parameter can
    // turn it off (cpp/CMakeLists.txt).
    config.inputGuard = true;
#endif

    // Leaked deliberately: main() returns straight after registering the
    // callback and the app has to outlive it. The browser tab's teardown is
    // the process exit here.
    g_app = new flix::App();
    std::string error;
    if (!g_app->openWindow(config, error)) {
        std::fprintf(stderr, "could not start: %s\n", error.c_str());
        return 1;
    }
    static flix::AppConfig pending;
    pending = config;
    // Start the client after the first paint.
    // Callback time O(1), space O(1).
    flix::web::afterPaint([] { startClient(pending); });
    return 0;
#else
    flix::App app;
    std::string error;
    if (!app.start(config, error)) {
        std::fprintf(stderr, "could not start: %s\n", error.c_str());
        return 1;
    }
    app.run();
    return 0;
#endif
}
