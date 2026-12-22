// The connection screen and login form share the title backdrop. Both must work before the
// player has a profile or a flower.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/app.h"

#include <cstdlib>
#include <limits>

#include "client/app_internal.h"
#include "client/ui/draw.h"
#include "client/ui/text_input.h"

namespace flix {

using namespace flix::ui;

namespace {

/// Layout constants for the shell, in design units like everything else. Kept
/// local because nothing outside this file positions these; the shared values
/// that widgets derive from live in theme.h.
constexpr double kLoginFormWidth = 400;
constexpr double kLoginFormHeight = 500;
constexpr double kRegisterFormHeight = 600;
constexpr double kFieldHeight = 40;
constexpr double kButtonHeight = 40;
constexpr double kAdvancedHeight = 35;
/// How long an automatic sign-in may keep the form hidden. A server that never
/// answers must still leave the player a way in.
constexpr double kAutoAuthPatienceSeconds = 10.0;

// Get the centred.
// Time O(1), space O(1).
Rect centred(double width, double height, int viewW, int viewH, double yOffset = 0) {
    return {(viewW - width) * 0.5, (viewH - height) * 0.5 + yOffset, width, height};
}

/// The screen a tab lands on when its account signs in somewhere else: the
/// title, why this tab stopped, and the one button that takes it back. One
/// function for both passes, like authLayout, so the button is clicked where
/// it is painted.
struct ReplacedLayout {
    double titleY = 0;
    double reasonY = 0;
    double hintY = 0;
    Rect play;
};

// Lay out the replaced.
// Time O(1), space O(1).
ReplacedLayout replacedLayout(int viewW, int viewH) {
    const double centreY = viewH * 0.5;
    ReplacedLayout layout;
    // The title where the connecting screen puts it, so a tab that was on the
    // title screen when it was replaced does not see it jump.
    layout.titleY = centreY - 200.0;
    layout.reasonY = centreY - 40.0;
    layout.hintY = centreY - 6.0;
    layout.play = centred(240.0, 50.0, viewW, viewH, 50.0);
    return layout;
}

// Drawing and hit testing use the same rectangles, including the extra fields shown during
// registration.
struct AuthLayout {
    Rect username;
    Rect password;
    Rect confirmation; ///< registering only
    Rect advanced;     ///< the Advanced Settings disclosure
    Rect serverIp;     ///< only while the disclosure is open
    Rect action;       ///< Login, or Register while registering
    Rect secondary;    ///< Register (switches mode), or Register Offline
    Rect guest;        ///< login only
    // The entire row is clickable, even to either side of the link.
    Rect modeLink;
    double headingY = 0;
    /// The guest hint in login mode, the mode link's text in register mode.
    double hintY = 0;
    double bottomY = 0; ///< below every control, for the message line
};

// Lay out the authentication.
// Time O(1), space O(1).
AuthLayout authLayout(int viewW, int viewH, bool registering, bool advancedOpen) {
    const double formHeight = registering ? kRegisterFormHeight : kLoginFormHeight;
    const Rect form = centred(kLoginFormWidth, formHeight, viewW, viewH);
    const double x = form.x + 20;
    const double w = form.w - 40;

    // A single walk down the form, as auth_form.ts does it: every offset here
    // is one of its `currentY +=` steps, in the same order. Deriving the
    // rectangles from absolute constants instead is how the two drift apart
    // the first time a row is inserted.
    AuthLayout layout;
    double y = form.y + 30;
    layout.headingY = y;
    y += 50;
    y += 10;

    layout.username = {x, y, w, kFieldHeight};
    y += kFieldHeight + 15;
    layout.password = {x, y, w, kFieldHeight};
    y += kFieldHeight + 15;
    if (registering) {
        layout.confirmation = {x, y, w, kFieldHeight};
        y += kFieldHeight + 15;
    }

    layout.advanced = {x, y, w, kAdvancedHeight};
    y += kAdvancedHeight + 10;
    if (advancedOpen) {
        layout.serverIp = {x, y, w, kFieldHeight};
        y += kFieldHeight + 15;
    }
    y += 10;

    layout.action = {x, y, w, kButtonHeight};
    y += kButtonHeight + 10;
    layout.secondary = {x, y, w, kButtonHeight};
    y += kButtonHeight + 10;

    if (registering) {
        layout.modeLink = {0, y, static_cast<double>(viewW), 20};
        layout.hintY = y + 10;
        layout.bottomY = y + 20;
    } else {
        const double guestWidth = w * 0.5;
        const double guestHeight = kButtonHeight * 0.8;
        layout.guest = {x + (w - guestWidth) * 0.5, y, guestWidth, guestHeight};
        y += guestHeight + 4;
        layout.hintY = y + 6;
        layout.bottomY = y + 12;
    }
    return layout;
}

// Use one hit test for hover, press and release.
// Look up the authentication control at the given position.
// Time O(1), space O(1).
std::string authControlAt(const AuthLayout& layout, bool registering, Vec2 mouse) {
    if (hit(layout.advanced, mouse)) return "toggleAdvanced";
    if (registering) {
        if (hit(layout.action, mouse)) return "register";
        if (hit(layout.secondary, mouse)) return "offline";
        if (hit(layout.modeLink, mouse)) return "showLogin";
        return {};
    }
    if (hit(layout.action, mouse)) return "login";
    if (hit(layout.secondary, mouse)) return "showRegister";
    if (hit(layout.guest, mouse)) return "guest";
    return {};
}

} // namespace

// Update the connection screen.
// Time O(bytes + frames), space O(bytes).
void App::updateConnecting() {
    if (net_.status() != NetClient::Status::Ready) return;

    // --login is the only way to photograph the auth form on a machine that
    // has logged in before: a stored token would otherwise resume past it.
    if (config_.forceLogin) storedToken_.clear();

    if (!config_.forceLogin && !config_.autoUsername.empty()) {
        // A scripted run has no one to type. It also must not race a stored
        // token: the two answers would arrive interleaved and whichever lost
        // would look like a rejection.
        storedToken_.clear();
        usernameField_ = config_.autoUsername;
        passwordField_ = config_.autoPassword;
        autoLogin_ = AutoLogin::Registering;
        net_.requestRegister(config_.autoUsername, config_.autoPassword);
    } else if (!storedToken_.empty()) {
        // A returning player skips the form entirely. If the server rejects
        // the token, handleAuthResult clears its own copy and the login form
        // is already the screen we are on, so there is nothing to unwind.
        net_.resumeSession(storedToken_);
        storedToken_.clear();
        autoAuthSentAt_ = timeSeconds_;
    } else if (!config_.forceLogin) {
        // A first visit -- nothing stored -- plays straight away on a guest
        // account the server makes and names. Its owner can pick a username
        // and a password later, in the Account panel. The form is only what a
        // refusal falls back to: the registration limits are shared with
        // Register, and an address past them is sent to log in instead.
        net_.requestGuest();
        autoAuthSentAt_ = timeSeconds_;
    }
    screen_ = Screen::Login;
}

// Check whether a sign-in request is pending.
// Time O(1), space O(1).
bool App::authInFlight() const {
    return autoAuthSentAt_ >= 0 && net_.status() == NetClient::Status::Ready &&
           timeSeconds_ - autoAuthSentAt_ < kAutoAuthPatienceSeconds;
}

// Read a sign-in field.
// Time O(bytes), space O(bytes).
std::string* App::authValue(int index) {
    const int serverField = registering_ ? 3 : 2;
    if (index == 0) return &usernameField_;
    if (index == 1) return &passwordField_;
    if (registering_ && index == 2) return &confirmPasswordField_;
    if (index == serverField) return &serverField_;
    return nullptr;
}

// Focus a sign-in field.
// Time O(bytes), space O(bytes).
void App::focusAuthField(int index) {
    if (focusedField_ == index) return;
    focusedField_ = index;
    std::string* value = authValue(index);
    if (!value) {
        authField_.blur();
        return;
    }
    // Select the old value so the first keystroke replaces it.
    authField_.focus(*value, timeSeconds_);
}

// Process sign-in screen input.
// Time O(bytes + T), space O(bytes + S).
void App::updateLogin(double dt) {
    (void)dt;
    if (net_.status() == NetClient::Status::LoggedIn) {
        screen_ = Screen::Lobby;
        return;
    }
    // Nothing on the form is drawn while an automatic sign-in is waiting, so
    // nothing on it can be used either. Once it stops waiting -- answered,
    // refused, or given up on -- the flag goes, so a later drop and redial
    // cannot bring the status line back over a form the player is using.
    if (authInFlight()) return;
    autoAuthSentAt_ = -1;

    if (!config_.autoUsername.empty()) {
        // A name already taken is the normal case on a second run against the
        // same database, so fall back to logging in exactly once. Anything
        // else is a real refusal and must not be retried in a loop.
        if (autoLogin_ == AutoLogin::Registering && net_.authStatus != net::AuthStatus::Ok) {
            if (net_.authStatus == net::AuthStatus::UsernameTaken) {
                autoLogin_ = AutoLogin::LoggingIn;
                net_.requestLogin(config_.autoUsername, config_.autoPassword);
            } else {
                autoLogin_ = AutoLogin::Failed;
            }
        }
        return;
    }

    // An action deferred while the socket was pointed at a new endpoint. The
    // request itself could not travel: it would have gone out on the socket
    // that was being replaced.
    if (!pendingAuth_.empty() && net_.status() == NetClient::Status::Ready) {
        const std::string action = pendingAuth_;
        pendingAuth_.clear();
        submitAuth(action);
        return;
    }

    const AuthLayout layout =
        authLayout(window_.width(), window_.height(), registering_, advancedOpen_);
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};

    // Tab stays within the visible fields and leaves an unfocused form alone.
    const int fieldCount = (registering_ ? 3 : 2) + (advancedOpen_ ? 1 : 0);
    if (focusedField_ >= 0 && window_.keyPressed(Key::Tab)) {
        focusAuthField((focusedField_ + 1) % fieldCount);
    }

    // Keep the input limits in sync with the server.
    const int serverField = registering_ ? 3 : 2;
    if (focusedField_ == 0)
        editText(usernameField_, 50, authField_);
    else if (focusedField_ == 1)
        editText(passwordField_, 100, authField_, true);
    else if (registering_ && focusedField_ == 2) {
        editText(confirmPasswordField_, 100, authField_, true);
    }
    // The endpoint field alone is uncapped: auth_form.ts:414 falls through to a
    // bare `this.serverIP += e.key`, and only the three credential fields carry
    // a maxlength.
    else if (advancedOpen_ && focusedField_ == serverField) {
        editText(serverField_, std::numeric_limits<std::size_t>::max(), authField_);
    }

    // The two unmasked fields answer for their own pointer, so a click places
    // the caret and a drag selects. The masked pair keep their caret at the end.
    if (focusedField_ == 0 || (advancedOpen_ && focusedField_ == serverField)) {
        const Rect box = focusedField_ == 0 ? layout.username : layout.serverIp;
        std::string& value = focusedField_ == 0 ? usernameField_ : serverField_;
        ui::trackTextMouse(window_, authField_, box,
                           ui::inputFieldRun(box, value, authField_, ui::InputLook::Auth), value,
                           timeSeconds_);
    }

    // Enter belongs to the form only while a field has focus.
    if (focusedField_ >= 0 && window_.keyPressed(Key::Enter)) {
        submitAuth(registering_ ? "register" : "login");
        return;
    }

    // The icon strip is painted over this form and answers for its own
    // buttons. A click it takes must not also press a control behind it, nor
    // blur the field the player was typing in.
    if (menus_.capturesMouse(mouse)) {
        pressedControl_.clear();
        return;
    }

    if (window_.mousePressed(MouseButton::Left)) {
        pressedControl_ = authControlAt(layout, registering_, mouse);
    }
    if (!window_.mouseReleased(MouseButton::Left)) return;
    pressedControl_.clear();

    const std::string control = authControlAt(layout, registering_, mouse);
    if (!control.empty()) {
        submitAuth(control);
        return;
    }

    // Anything that is not a control and not a field blurs, which restores
    // both placeholders and takes the caret away.
    if (hit(layout.username, mouse))
        focusAuthField(0);
    else if (hit(layout.password, mouse))
        focusAuthField(1);
    else if (registering_ && hit(layout.confirmation, mouse))
        focusAuthField(2);
    else if (advancedOpen_ && hit(layout.serverIp, mouse))
        focusAuthField(serverField);
    else
        focusAuthField(-1);
}

// Submit the sign-in form.
// Time O(n), space O(bytes).
void App::submitAuth(const std::string& action) {
    if (action == "toggleAdvanced") {
        advancedOpen_ = !advancedOpen_;
        // Folding the drawer away must not leave the caret on a field nobody
        // can see any more.
        if (!advancedOpen_ && focusedField_ >= (registering_ ? 3 : 2)) focusedField_ = -1;
        return;
    }
    if (action == "showRegister" || action == "showLogin") {
        registering_ = (action == "showRegister");
        focusedField_ = -1;
        loginMessage_.clear();
        return;
    }
    if (action == "offline") {
        // The standalone client needs a server to create accounts.
        loginMessage_ = "Offline play is not available in this client";
        return;
    }

    // A changed endpoint has to be reached before anything can be asked of it,
    // and the request cannot ride the socket that is being replaced.
    if (retargetServer()) {
        pendingAuth_ = action;
        return;
    }

    loginMessage_.clear();
    if (action == "guest") {
        // The server names the guest and keeps its password to itself: the
        // session token that comes back is the account's only credential, and
        // the Account panel is where its owner turns it into a real one.
        net_.requestGuest();
        return;
    }
    if (action == "register") {
        if (passwordField_ != confirmPasswordField_) {
            loginMessage_ = "Passwords do not match";
            return;
        }
        net_.requestRegister(usernameField_, passwordField_);
        return;
    }
    net_.requestLogin(usernameField_, passwordField_);
}

// Retarget the server.
// Time O(n), space O(bytes).
bool App::retargetServer() {
    if (serverField_.empty()) return false;

    std::string host = serverField_;
    std::uint16_t port = config_.port;
    // "host", "host:port". A bracketed IPv6 literal is not offered here, and
    // the last colon rule would misread one, so only a single colon counts.
    const std::size_t colon = host.rfind(':');
    if (colon != std::string::npos && host.find(':') == colon) {
        const int parsed = std::atoi(host.c_str() + colon + 1);
        if (parsed > 0 && parsed <= 65535) port = static_cast<std::uint16_t>(parsed);
        host.erase(colon);
    }
    if (host.empty() || (host == config_.host && port == config_.port)) return false;

    config_.host = host;
    config_.port = port;
    loginMessage_.clear();
    net_.connect(host, port);
    return true;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

// Render the connection status.
// Time O(bytes + T), space O(bytes + S) (including text() and drawTitleStatus()).
void App::drawConnectionState(Canvas& canvas, double time) {
    TextStyle style;
    style.size = kHeadingSize;
    style.align = Align::Centre;

    if (screen_ == Screen::Disconnected) {
        style.fill = kDanger;
        text(canvas, net_.lastError().empty() ? "Disconnected" : ("Disconnected: " + net_.lastError()),
             canvas.width() * 0.5, canvas.height() * 0.5, style);
        // Said only while it is true. A handshake the server REFUSED is not
        // redialled -- see NetClient::handleWelcome -- and promising a
        // reconnection that is never coming is worse than the bare refusal.
        if (net_.reconnecting()) {
            style.size = 18.0;
            text(canvas, "Reconnecting...", canvas.width() * 0.5, canvas.height() * 0.5 + 34.0, style);
        }
        return;
    }

    drawTitleStatus(canvas, "Connecting...");
    (void)time;
}

// Render the title status.
// Time O(T), space O(S) (including text() and drawStatsCounters()).
void App::drawTitleStatus(Canvas& canvas, const std::string& status) {
    TextStyle title;
    title.size = 48.0;
    title.align = Align::Centre;
    text(canvas, "flowrix beta", canvas.width() * 0.5, canvas.height() * 0.5 - 200.0, title);

    // Half the title's point size: the line under the heading is a status,
    // not a second heading (src/title_screen/index.ts:1264-1265).
    TextStyle style;
    style.size = 24.0;
    style.align = Align::Centre;
    text(canvas, status, canvas.width() * 0.5, canvas.height() * 0.5, style);
    if (statsVisible()) drawStatsCounters(canvas, true);
}

// Update the session replacement screen.
// Time O(n), space O(bytes).
void App::updateSessionReplaced() {
    // A click, and only a click: ENTER would let a keystroke meant for
    // something else take the account back from the tab now playing it.
    if (!window_.mousePressed(MouseButton::Left)) return;
    const ReplacedLayout layout = replacedLayout(window_.width(), window_.height());
    if (!hit(layout.play, {window_.mouseX(), window_.mouseY()})) return;

    // A fresh socket, and the handshake on it counts as a reconnection:
    // onReconnected presents the token this client kept, and signing the
    // account in HERE is exactly what closes it on the other tab. That tab
    // then lands on this same screen, and the player can hand it back again.
    net_.redial();
    screen_ = Screen::Connecting;
}

// Render the session replacement notice.
// Time O(bytes + pixels), space O(bytes + pixels).
void App::drawSessionReplaced(Canvas& canvas, double time) {
    (void)time; // static: the only thing that changes is the button's hover
    const ReplacedLayout layout = replacedLayout(canvas.width(), canvas.height());
    const double centreX = canvas.width() * 0.5;
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    const bool over = pointerInWindow(window_) && hit(layout.play, mouse);

    TextStyle title;
    title.size = 48.0;
    title.align = Align::Centre;
    text(canvas, "flowrix beta", centreX, layout.titleY, title);

    // The server's words when it sent any, which it always does; the fallback
    // is only what an empty string would otherwise leave blank.
    TextStyle reason;
    reason.size = 24.0;
    reason.align = Align::Centre;
    text(canvas,
         net_.lastError().empty() ? "You logged in from another tab or device." : net_.lastError(),
         centreX, layout.reasonY, reason);

    TextStyle hint;
    hint.size = 16.0;
    hint.align = Align::Centre;
    text(canvas, "Only one tab can play an account at a time.", centreX, layout.hintY, hint);

    ButtonStyle play;
    play.fill = kAccent;
    play.textSize = 22.0;
    button(canvas, layout.play, "Play on this tab", over, over && window_.mouseDown(MouseButton::Left),
           play);
}

// Render the sign-in screen.
// Time O(bytes + T), space O(bytes + S).
void App::drawLogin(Canvas& canvas, double time) {
    // The sign-in this client sent on its own is still out: the connecting
    // screen's line rather than a form that is about to vanish.
    if (authInFlight()) {
        drawTitleStatus(canvas, "Connecting...");
        return;
    }
    const AuthLayout layout = authLayout(canvas.width(), canvas.height(), registering_, advancedOpen_);
    const double centreX = canvas.width() * 0.5;
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    // Cancel a held press when the pointer leaves the window.
    const std::string hovered =
        pointerInWindow(window_) ? authControlAt(layout, registering_, mouse) : std::string{};
    const std::string pressed = pointerInWindow(window_) ? pressedControl_ : std::string{};

    TextStyle title;
    title.size = 48;
    title.align = Align::Centre;
    // Let the title scroll off short screens so it never covers the form.
    text(canvas, "flowrix beta", centreX, canvas.height() * 0.5 - 400.0, title);

    TextStyle heading;
    heading.size = 28;
    heading.align = Align::Centre;
    text(canvas, registering_ ? "Register" : "Login", centreX, layout.headingY, heading);

    const int serverField = registering_ ? 3 : 2;
    // Only the focused field should draw the shared caret.
    // Build the field.
    // Callback time O(bytes + pixels), space O(bytes + pixels).
    const auto field = [&](Rect box, const std::string& value, const char* placeholder, int index,
                           bool masked) {
        inputField(canvas, box, value, placeholder, focusedField_ == index, time,
                   focusedField_ == index ? &authField_ : nullptr, masked, InputLook::Auth);
    };
    field(layout.username, usernameField_, "Username", 0, false);
    field(layout.password, passwordField_, "Password", 1, true);
    if (registering_) {
        field(layout.confirmation, confirmPasswordField_, "Confirm Password", 2, true);
    }
    if (advancedOpen_) field(layout.serverIp, serverField_, "Server IP", serverField, false);

    ButtonStyle advancedStyle;
    advancedStyle.fill = 0x7B2FA0u;
    advancedStyle.outlineWidth = 4.0;
    advancedStyle.radius = 5.0;
    advancedStyle.textSize = 14.0;
    button(canvas, layout.advanced, advancedOpen_ ? "Advanced Settings [^]" : "Advanced Settings [v]",
           hovered == "toggleAdvanced", pressed == "toggleAdvanced", advancedStyle);

    ButtonStyle actionStyle;
    actionStyle.fill = 0x8A2BE2u;
    actionStyle.radius = 5.0;
    actionStyle.textSize = 18.0;
    ButtonStyle quietStyle = actionStyle;
    quietStyle.fill = 0x6A1B9Au;

    if (registering_) {
        button(canvas, layout.action, "Register", hovered == "register", pressed == "register",
               actionStyle);
        button(canvas, layout.secondary, "Register Offline", hovered == "offline", pressed == "offline",
               quietStyle);

        TextStyle link;
        link.size = 14.0;
        link.align = Align::Centre;
        link.strokeWidth = 0;
        link.fill = hovered == "showLogin" ? kPaper : 0xE0B0FFu;
        text(canvas, "Already have an account? Login", centreX, layout.hintY, link);
    } else {
        button(canvas, layout.action, "Login", hovered == "login", pressed == "login", actionStyle);
        button(canvas, layout.secondary, "Register", hovered == "showRegister",
               pressed == "showRegister", actionStyle);
        button(canvas, layout.guest, "Guest", hovered == "guest", pressed == "guest", quietStyle);

        TextStyle hint;
        hint.size = 11.0;
        hint.align = Align::Centre;
        hint.strokeWidth = 0;
        hint.fill = 0xFF9800u;
        text(canvas, "Pick a username and password later, in the Account menu", centreX, layout.hintY,
             hint);
    }

    // Keep errors below the buttons so the player can retry.
    if (!loginMessage_.empty()) {
        TextStyle error;
        error.size = 14;
        error.align = Align::Centre;
        error.fill = kDanger;
        text(canvas, loginMessage_, centreX, layout.bottomY + 24, error);
    }
    if (statsVisible()) drawStatsCounters(canvas, true);
}

} // namespace flix
