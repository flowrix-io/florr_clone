// Account.
//
// The one card about the account itself rather than anything it owns: who is
// signed in, the username a guest may pick -- once -- the password, signing in
// to a different account, and Log Out. A first visit lands on a guest account
// the server made and named (App::updateConnecting), so this card, not a login
// form, is where a player turns that into an account of their own.
//
// Every control here is a request to the server. The card checks what can be
// checked on this side of the round trip and puts the server's answer under
// the form that asked; it decides nothing. Which sections it shows is the
// Profile's two account flags: the username form only for a guest, and the
// password form without its "current" box for an account whose owner was never
// told one.
//
// The card opens on a home page -- who is signed in, what the account can do,
// the privacy switch and Log Out. A guest's home page carries the sign-up form
// itself (a username and a password in one go), since that is what a guest is
// here for, and a Log In button. A named account gets a button each for its
// password and Switch Account. Those buttons swap the card to a page holding
// that one form, with a Back button to return. Only the page on show has
// boxes, so Tab and Enter only ever reach the form the player is looking at.
//
// The privacy switch is the one control that is not a form: a toggle whose
// value is the server's (Profile::profileHidden). While a click's answer is
// out the box shows what was asked for, so it does not flick back for a
// round trip; whatever the next Profile says is what it shows after.
//
// The password form and Log Out used to be the settings card's Advanced tab's
// account block, and keep its look: captions over standard square inputs,
// gardn buttons, one caret shared by every box.
//
// Like the settings card, its state lives at file scope: there is exactly one
// account card in the process, so a file-scope instance is the same thing as a
// member, and AccountPanel stays a plain class beside its siblings.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <array>
#include <string>

#include "client/ui/menu_theme.h"
#include "client/ui/menus.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "shared/core/text.h"

namespace flix {

using namespace flix::ui;

namespace {

// --- layout -----------------------------------------------------------------

constexpr double kWidth = 420.0;
constexpr double kHeight = 700.0;
constexpr double kPad = 15.0;
constexpr double kHeaderHeight = 30.0;
constexpr double kFieldHeight = 32.0;
constexpr double kFieldGap = 8.0;
constexpr double kButtonWidth = 160.0;
constexpr double kButtonHeight = 32.0;
/// The home page's buttons, one per page: the column's width, and taller.
constexpr double kChoiceHeight = 46.0;
constexpr double kChoiceTextSize = 18.0;
/// A page's Back button.
constexpr double kBackWidth = 84.0;
constexpr double kBackHeight = 28.0;
constexpr double kSectionGap = 18.0;
/// Chrome reports 100 CSS px of deltaY per wheel notch; SDL reports one notch
/// as 1.0. The settings card's step, for the same reason.
constexpr double kWheelStep = 100.0;
/// How long a button that asks twice stays armed after the first click.
constexpr double kArmSeconds = 4.0;
/// The settings card's checkbox: its size, and the height of its row.
constexpr double kToggleSize = 22.0;
constexpr double kToggleRow = 32.0;
/// How long the privacy switch shows the value it asked for before it goes
/// back to what the Profile says: the server answers every request, so this
/// is only for an answer that went missing.
constexpr double kToggleWaitSeconds = 5.0;

// --- palette ----------------------------------------------------------------

// The settings card's, which is where these controls came from.
constexpr std::uint32_t kActionFill = 0x5A9FDBu;
constexpr std::uint32_t kNeutralFill = 0xA3A3A3u;
constexpr std::uint32_t kDangerFill = 0xCC4444u;
/// Create Account: the one green on the card, the primary action of a guest's
/// page.
constexpr std::uint32_t kSignUpFill = 0x3DBB55u;
/// The quiet line under a heading: white, a little lilac, so it reads as a
/// note on the card rather than as one more heading.
constexpr std::uint32_t kNoteFill = 0xEBDDF7u;
constexpr std::uint32_t kGuestBadge = 0xFFDD66u;

// --- the account's rules, as far as this side can check them ----------------

/// Database::validUsername's length. The server checks the rest of the rule
/// and says which part a name broke; this is only what a field cuts at.
constexpr std::size_t kMaxUsernameBytes = 16;
/// The settings card's three password limits, which moved here with the form:
/// bcrypt stops at 72 bytes, so a new password may not run past it; the
/// current one takes what the login box takes, because an imported account may
/// hold something longer; and eight is Database::validPassword's floor.
constexpr std::size_t kMaxNewPasswordBytes = 72;
constexpr std::size_t kMaxTypedPasswordBytes = 100;
constexpr std::size_t kMinNewPasswordBytes = 8;
/// The login box's cap (App::updateLogin): an account made under an older rule
/// can be longer than the sixteen a new one may have.
constexpr std::size_t kMaxLoginNameBytes = 50;

// --- what the card can point at ---------------------------------------------

/// Every box on the card, in the order Tab walks them. Not every one is shown:
/// see fieldShown().
enum Field : int {
    kUsername,
    kCurrentPassword,
    kNewPassword,
    kConfirmPassword,
    kLoginName,
    kLoginPassword,
    kFieldCount,
};

enum Button : int {
    kNoButton = -1,
    kSignUp,
    kChangePassword,
    kLogIn,
    kLogOut,
    kOpenPassword,
    kOpenLogIn,
    kBack,
};

/// Which page the card is on. Home has the buttons that open the others, and
/// for a guest the sign-up form.
enum class Page { Home, Password, LogIn };

// Check whether the value is masked.
// Time O(1), space O(1).
bool masked(int field) {
    return field == kCurrentPassword || field == kNewPassword || field == kConfirmPassword ||
           field == kLoginPassword;
}

// Get the field cap.
// Time O(1), space O(1).
std::size_t fieldCap(int field) {
    switch (field) {
        case kUsername:
            return kMaxUsernameBytes;
        case kCurrentPassword:
            return kMaxTypedPasswordBytes;
        case kNewPassword:
        case kConfirmPassword:
            return kMaxNewPasswordBytes;
        case kLoginName:
            return kMaxLoginNameBytes;
        default:
            return kMaxTypedPasswordBytes;
    }
}

/// Whether the box is on the page on show, for this account. A guest's home
/// page asks for a name and -- unless the guest already set one -- a password;
/// the password page asks for the current one only of an account that has one
/// to type.
/// Check whether the field is shown.
/// Time O(1), space O(1).
bool fieldShown(int field, Page page, const Profile& profile) {
    switch (page) {
        case Page::Home:
            if (!profile.guest) return false;
            if (field == kUsername) return true;
            return (field == kNewPassword || field == kConfirmPassword) && !profile.hasPassword;
        case Page::Password:
            if (field == kCurrentPassword) return profile.hasPassword;
            return field == kNewPassword || field == kConfirmPassword;
        case Page::LogIn:
            return field == kLoginName || field == kLoginPassword;
    }
    return false;
}

// --- state ------------------------------------------------------------------

/// One request's progress, as the card shows it under its form.
struct RequestLine {
    /// Between sending and reading the answer. The button greys out and stops
    /// firing, so a second click cannot race the first one's answer.
    bool pending = false;
    bool ok = false;
    std::string message;

    // Clear the request line.
    // Time O(1), space O(1).
    void clear() {
        pending = false;
        ok = false;
        message.clear();
    }
};

struct PanelState {
    std::array<std::string, kFieldCount> values{};
    /// One caret for every box, as the auth form keeps one for its four: only
    /// the focused box has a caret to draw.
    ui::TextFieldState caret;
    int focused = -1; ///< a Field, or -1
    int pressed = kNoButton;
    Page page = Page::Home;

    RequestLine signup;
    RequestLine password;
    RequestLine login;
    /// What the last finished form achieved, shown on the home page it
    /// returned to: "Password saved.", "Logged in as ...".
    std::string notice;

    /// Sign Up is two requests, the name and then the password, because the
    /// server takes them as two. The password waits here between them -- not
    /// in the box, which closing the card clears -- and `signupNaming` says
    /// the name's answer is the one still due.
    bool signupNaming = false;
    bool signupSettingPassword = false;
    std::string signupPassword;

    /// The two buttons that ask twice: leaving an account that has no
    /// password to come back with -- by switching away from it, or by logging
    /// out of it. The button relabels and only a second click inside the
    /// window does anything, the settings card's Reset Tutorial guard.
    int armed = kNoButton;
    double armedUntil = 0;

    /// The privacy switch's request, while it is out: the value asked for,
    /// and when the box stops showing it if no Profile has said so by then.
    bool hidePending = false;
    bool hideWanted = false;
    double hideUntil = 0;

    /// Measured by the last paint, so the scroll range is the real one.
    double contentHeight = 0;
};

// Get the panel state.
// Time O(1), space O(1).
PanelState& panelState() {
    static PanelState s;
    return s;
}

// Focus the field.
// Time O(1), space O(1).
void focusField(PanelState& st, int field, double timeSeconds) {
    st.focused = field;
    if (field < 0) {
        st.caret.blur();
        return;
    }
    const std::string& value = st.values[static_cast<std::size_t>(field)];
    // A masked box takes the caret at the end rather than selecting all: it has
    // no visible selection to explain what a keystroke would replace.
    if (masked(field))
        st.caret.focusAtEnd(value, timeSeconds);
    else
        st.caret.focus(value, timeSeconds);
}

/// The next box Tab lands on, skipping the ones this page does not show.
/// Get next field.
/// Time O(1), space O(1).
int nextField(int from, Page page, const Profile& profile) {
    for (int step = 1; step <= kFieldCount; ++step) {
        const int field = (from + step) % kFieldCount;
        if (fieldShown(field, page, profile)) return field;
    }
    return -1;
}

/// Swaps the card to another page. Nothing typed on the last one comes along,
/// nor what it was told -- unless a request is still out, whose answer is due
/// and will land where it belongs.
/// Open the page.
/// Time O(values), space O(1).
void openPage(PanelState& st, Page page, double timeSeconds) {
    st.page = page;
    st.armed = kNoButton;
    st.pressed = kNoButton;
    focusField(st, -1, timeSeconds);
    for (std::size_t i = 0; i < st.values.size(); ++i)
        st.values[i].clear();
    for (RequestLine* line : {&st.signup, &st.password, &st.login}) {
        if (!line->pending) line->clear();
    }
    if (page != Page::Home) st.notice.clear();
}

// Check the armed now.
// Time O(1), space O(1).
bool armedNow(const PanelState& st, int button, double timeSeconds) {
    return st.armed == button && timeSeconds < st.armedUntil;
}

/// True when this click is the one that should act: the second inside the
/// window, or the only one when `ask` is false. Arms on a first click.
/// Confirm the account.
/// Time O(1), space O(1).
bool confirm(PanelState& st, int button, bool ask, double timeSeconds) {
    if (!ask || armedNow(st, button, timeSeconds)) {
        st.armed = kNoButton;
        return true;
    }
    st.armed = button;
    st.armedUntil = timeSeconds + kArmSeconds;
    return false;
}

// --- the requests -----------------------------------------------------------
//
// Each shared by its button and by Enter in its boxes, so the two cannot drift.

/// The password rules, checked on this side of the round trip. Empty when
/// `next` and `again` pass; `current` is only compared when there is one.
/// Get the password problem.
/// Time O(bytes), space O(1).
std::string passwordProblem(const std::string* current, const std::string& next,
                            const std::string& again) {
    if ((current && current->empty()) || next.empty() || again.empty()) {
        return "Fill in every field.";
    }
    if (next != again) return "The passwords do not match.";
    if (next.size() < kMinNewPasswordBytes) return "Password must be at least 8 characters.";
    if (current && next == *current) return "That is already your password.";
    return {};
}

// Submit the sign up.
// Time O(bytes + frames), space O(bytes).
void submitSignUp(MenuContext& ctx, PanelState& st) {
    const Profile& profile = ctx.net.profile();
    if (st.signup.pending || !profile.guest) return;
    const std::string name = trimmed(st.values[kUsername]);
    const bool needsPassword = !profile.hasPassword;
    st.signup.ok = false;
    if (name.empty()) {
        st.signup.message = "Pick a username.";
        return;
    }
    if (needsPassword) {
        const std::string problem =
            passwordProblem(nullptr, st.values[kNewPassword], st.values[kConfirmPassword]);
        if (!problem.empty()) {
            st.signup.message = problem;
            return;
        }
        st.signupPassword = st.values[kNewPassword];
    }
    ctx.net.requestSetUsername(name);
    st.signup.pending = true;
    st.signupNaming = true;
    st.signupSettingPassword = false;
    st.signup.message = "Creating your account...";
}

// Submit the password.
// Time O(bytes + frames), space O(bytes).
void submitPassword(MenuContext& ctx, PanelState& st) {
    if (st.password.pending) return;
    const bool hasPassword = ctx.net.profile().hasPassword;
    const std::string& current = st.values[kCurrentPassword];
    const std::string& next = st.values[kNewPassword];
    const std::string& again = st.values[kConfirmPassword];

    st.password.ok = false;
    const std::string problem = passwordProblem(hasPassword ? &current : nullptr, next, again);
    if (!problem.empty()) {
        st.password.message = problem;
        return;
    }
    // An account with no password has no current one to send; the server does
    // not read the field for it (ClientMessage::ChangePassword).
    ctx.net.requestChangePassword(hasPassword ? current : std::string(), next);
    st.password.pending = true;
    st.password.message = hasPassword ? "Changing..." : "Setting...";
}

// Submit the login.
// Time O(bytes + frames), space O(bytes).
void submitLogin(MenuContext& ctx, PanelState& st) {
    if (st.login.pending) return;
    const std::string name = trimmed(st.values[kLoginName]);
    const std::string& password = st.values[kLoginPassword];
    st.login.ok = false;
    if (name.empty() || password.empty()) {
        st.login.message = "Type the account's username and password.";
        st.armed = kNoButton;
        return;
    }
    // Leaving an account with no password is leaving it for good: nothing but
    // this client's token opens it, and signing in elsewhere replaces that.
    if (!confirm(st, kLogIn, !ctx.net.profile().hasPassword, ctx.timeSeconds)) {
        st.login.message.clear();
        return;
    }
    ctx.net.requestLogin(name, password);
    st.login.pending = true;
    st.login.message = "Logging in...";
}

// --- primitives -------------------------------------------------------------

// Get the body style.
// Time O(1), space O(1).
TextStyle bodyStyle(double size, std::uint32_t fill, Align align = Align::Left) {
    TextStyle style;
    style.size = size;
    style.fill = fill;
    style.stroke = kInk;
    style.align = align;
    return style;
}

// Get the gardn style.
// Time O(1), space O(1).
ButtonStyle gardnStyle(std::uint32_t fill, double textSize) {
    ButtonStyle style;
    style.fill = fill;
    style.outlineWidth = 3.0;
    style.radius = 3.0;
    style.textSize = textSize;
    return style;
}

/// The layout cursor and the widgets the sections share. Hover and click are
/// answered inline, next to the geometry that produced them, as the settings
/// card's Painter does.
struct Painter {
    MenuContext& ctx;
    PanelState& st;
    double x = 0;
    double w = 0;
    bool inView = false;
    double cy = 0;
    bool consumed = false;

    // Get the canvas.
    // Time O(1), space O(1).
    Canvas& canvas() const { return ctx.canvas; }
    // Check whether the pointer is over the painter.
    // Time O(1), space O(1).
    bool over(Rect r) const { return inView && r.contains(ctx.mouse()); }

    // Click the selected control.
    // Time O(1), space O(1).
    bool click(Rect r) {
        if (!over(r) || !ctx.released()) return false;
        consumed = true;
        return true;
    }

    // Build the heading.
    // Time O(bytes + pixels), space O(bytes + pixels).
    void heading(const std::string& caption) {
        text(canvas(), caption, x, cy + 10.0, bodyStyle(15.0, kPaper));
        cy += 26.0;
    }

    /// A line of explanation, word-wrapped to the column: the card is narrow
    /// and these are sentences.
    /// Note the painter.
    /// Time O(bytes^2 + T), space O(bytes + S).
    void note(const std::string& caption, std::uint32_t fill = kNoteFill) {
        constexpr double kSize = 12.0;
        std::string line;
        std::size_t at = 0;
        // Write the pending output.
        // Callback time O(bytes + pixels), space O(bytes + pixels).
        const auto flush = [&] {
            text(canvas(), line, x, cy + 8.0, bodyStyle(kSize, fill));
            cy += 18.0;
            line.clear();
        };
        while (at < caption.size()) {
            const std::size_t space = caption.find(' ', at);
            const std::size_t end = space == std::string::npos ? caption.size() : space;
            const std::string word = caption.substr(at, end - at);
            const std::string joined = line.empty() ? word : line + " " + word;
            if (!line.empty() && measure(joined, kSize) > w) {
                flush();
                line = word;
            } else {
                line = joined;
            }
            at = end + 1;
        }
        if (!line.empty()) flush();
        cy += 2.0;
    }

    /// One box, focused by a click on its release -- through click(), so the
    /// same release does not then read as a click on nothing and blur it.
    /// Build the field.
    /// Time O(n^2), space O(bytes + pixels).
    void field(int id, const char* placeholder) {
        const auto at = static_cast<std::size_t>(id);
        const Rect box{x, cy, w, kFieldHeight};
        const bool focused = st.focused == id;
        inputField(canvas(), box, st.values[at], placeholder, focused, ctx.timeSeconds,
                   focused ? &st.caret : nullptr, masked(id));
        // The unmasked boxes answer for their own pointer while they hold the
        // caret, so a click places it and a drag selects. The masked ones keep
        // their caret at the end.
        if (focused && !masked(id) && inView) {
            trackTextMouse(ctx.window, st.caret, box, inputFieldRun(box, st.values[at], st.caret),
                           st.values[at], ctx.timeSeconds);
        }
        if (click(box) && !focused) focusField(st, id, ctx.timeSeconds);
        if (over(box)) ctx.window.setCursorShape(CursorShape::Text);
        cy += kFieldHeight + kFieldGap;
    }

    /// What the last request said, white while it is still out: "Setting..."
    /// is not a refusal, and red is what this row means when it is one.
    /// Build the answer.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    void answer(const RequestLine& line) {
        if (line.message.empty()) return;
        const std::uint32_t tone = line.pending ? kPaper : (line.ok ? kAccent : kDanger);
        text(canvas(), line.message, x, cy + 8.0, bodyStyle(12.0, tone));
        cy += 22.0;
    }

    /// One checkbox row, the whole row the target. Returns true when clicked.
    /// Toggle the painter.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    bool toggle(const std::string& caption, bool on) {
        const Rect row{x, cy, w, kToggleRow};
        const Rect box{x, cy + (kToggleRow - kToggleSize) * 0.5, kToggleSize, kToggleSize};
        ui::toggleBox(canvas(), box, on ? 1.0 : 0.0);
        text(canvas(), caption, x + kToggleSize + 8.0, box.y + kToggleSize * 0.5,
             bodyStyle(13.0, over(row) ? kNoteFill : kPaper));
        cy += kToggleRow + 4.0;
        return click(row);
    }

    /// A gardn button. Painted greyed and dead while `pending`: there is
    /// nothing to press until the answer lands. Returns true when clicked.
    /// Render a button.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    bool button(const std::string& caption, std::uint32_t fill, int id, bool pending) {
        const Rect r{x, cy, kButtonWidth, kButtonHeight};
        cy += kButtonHeight + 10.0;
        if (pending) {
            ui::button(canvas(), r, caption, false, false, gardnStyle(kNeutralFill, 14.0));
            return false;
        }
        if (over(r) && ctx.pressed()) st.pressed = id;
        ui::button(canvas(), r, caption, over(r), st.pressed == id, gardnStyle(fill, 14.0));
        return click(r);
    }

    /// One of the home page's buttons: the column's width and taller than a
    /// form's, so each thing the account can do is one plain target.
    /// Check the selected option.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    bool choice(const std::string& caption, std::uint32_t fill, int id) {
        const Rect r{x, cy, w, kChoiceHeight};
        cy += kChoiceHeight + 6.0;
        if (over(r) && ctx.pressed()) st.pressed = id;
        ui::button(canvas(), r, caption, over(r), st.pressed == id, gardnStyle(fill, kChoiceTextSize));
        return click(r);
    }

    /// A page's way home, above its heading.
    /// Go back to the previous screen.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    bool back() {
        const Rect r{x, cy, kBackWidth, kBackHeight};
        cy += kBackHeight + 14.0;
        if (over(r) && ctx.pressed()) st.pressed = kBack;
        ui::button(canvas(), r, "< Back", over(r), st.pressed == kBack, gardnStyle(kNeutralFill, 13.0));
        return click(r);
    }
};

/// Ends Sign Up, well or badly. A refused name leaves the player on the form
/// with what they typed; a saved account starts the home page afresh and says
/// so.
/// Finish the sign up.
/// Time O(bytes + values), space O(bytes).
void finishSignUp(MenuContext& ctx, PanelState& st, bool ok, const std::string& message) {
    st.signup.pending = false;
    st.signupNaming = false;
    st.signupSettingPassword = false;
    st.signupPassword.clear();
    if (ok) {
        openPage(st, Page::Home, ctx.timeSeconds);
        st.notice = "Account saved. Welcome, " + ctx.net.profile().username + "!";
        return;
    }
    st.signup.ok = false;
    st.signup.message = message;
}

/// Reads every answer the server has sent since the last frame.
/// Read the answers.
/// Time O(bytes + values + frames), space O(bytes).
void readAnswers(MenuContext& ctx, PanelState& st) {
    UsernameOutcome& named = ctx.net.usernameOutcome();
    if (named.pending) {
        named.pending = false;
        if (!st.signupNaming) {
            // Nothing on this card asked: an answer to a request from before
            // it was rebuilt, with no form left to put it under.
        } else if (!named.ok) {
            finishSignUp(ctx, st, false, named.message);
        } else if (!st.signupPassword.empty()) {
            // The name is the account's now; the password is the second half.
            st.signupNaming = false;
            st.signupSettingPassword = true;
            ctx.net.requestChangePassword(std::string(), st.signupPassword);
            st.signupPassword.clear();
            st.signup.message = "Saving your password...";
        } else {
            finishSignUp(ctx, st, true, {});
        }
    }

    PasswordOutcome& changed = ctx.net.passwordOutcome();
    if (changed.pending) {
        changed.pending = false;
        if (st.signupSettingPassword) {
            if (changed.ok) {
                finishSignUp(ctx, st, true, {});
            } else {
                // The name stuck and the password did not: the account is no
                // longer a guest, so the sign-up form is gone and the password page is
                // where this is finished.
                finishSignUp(ctx, st, false, {});
                st.signup.clear();
                openPage(st, Page::Password, ctx.timeSeconds);
                st.password.message =
                    "Your username is saved, but not the password: " + changed.message;
            }
        } else {
            st.password.pending = false;
            st.password.ok = changed.ok;
            st.password.message = changed.ok ? std::string() : changed.message;
            if (changed.ok) {
                openPage(st, Page::Home, ctx.timeSeconds);
                st.notice = "Password saved.";
            }
        }
    }

    SwitchOutcome& switched = ctx.net.switchOutcome();
    if (switched.pending) {
        switched.pending = false;
        st.login.pending = false;
        st.login.ok = switched.ok;
        st.login.message = switched.ok ? std::string() : switched.message;
        // A new account is a new card: nothing typed for the last one, and no
        // answer it was given, belongs on this one.
        if (switched.ok) {
            st.signup.clear();
            st.password.clear();
            openPage(st, Page::Home, ctx.timeSeconds);
            st.notice = "Logged in as " + ctx.net.profile().username + ".";
        }
    }

    // The privacy switch settles the moment the Profile agrees with it, or
    // when it has waited long enough to stop believing an answer is coming.
    if (st.hidePending && (ctx.net.profile().profileHidden == st.hideWanted ||
                           ctx.timeSeconds >= st.hideUntil || !ctx.net.haveSession())) {
        st.hidePending = false;
    }

    // A request whose answer can no longer arrive must not leave its form dead
    // forever: the socket that would have carried it is gone.
    if (!ctx.net.haveSession()) {
        if (st.signup.pending) finishSignUp(ctx, st, false, "Lost the connection. Try again.");
        for (RequestLine* line : {&st.password, &st.login}) {
            if (!line->pending) continue;
            line->pending = false;
            line->ok = false;
            line->message = "Lost the connection. Try again.";
        }
    }
}

} // namespace

// Get the preferred width.
// Time O(1), space O(1).
double AccountPanel::preferredWidth() {
    return kWidth;
}
// Get the preferred height.
// Time O(1), space O(1).
double AccountPanel::preferredHeight() {
    return kHeight;
}

// Reset the account panel.
// Time O(values), space O(1).
void AccountPanel::reset() {
    // Typed passwords and names do not outlive the card, and neither does what
    // the last attempt was told: reopening it is not a request to be shown a
    // stale refusal. A request still out stays pending -- its answer is due,
    // and readAnswers will put it where it belongs, so the card reopens on the
    // page that asked. Otherwise it reopens on the home page.
    PanelState& st = panelState();
    const bool waiting = st.signup.pending || st.password.pending || st.login.pending;
    openPage(st, waiting ? st.page : Page::Home, 0.0);
    st.notice.clear();
    scroll_.offset = 0;
}

// Render the account panel.
// Time O(bytes + T), space O(bytes + S).
bool AccountPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    PanelState& st = panelState();
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    const Profile& profile = ctx.net.profile();

    // As the settings card does it: a button is never painted pressed on the
    // frame it fires.
    if (ctx.released()) st.pressed = kNoButton;
    if (st.armed != kNoButton && ctx.timeSeconds >= st.armedUntil) st.armed = kNoButton;

    readAnswers(ctx, st);
    // A box the page no longer shows cannot keep the caret.
    if (st.focused >= 0 && !fieldShown(st.focused, st.page, profile)) {
        focusField(st, -1, ctx.timeSeconds);
    }

    // Keys first, so a keystroke shows in the paint that follows it.
    if (st.focused >= 0) {
        std::string& value = st.values[static_cast<std::size_t>(st.focused)];
        if (ctx.window.keyPressed(Key::Escape)) {
            focusField(st, -1, ctx.timeSeconds);
        } else if (ctx.window.keyPressed(Key::Tab)) {
            focusField(st, nextField(st.focused, st.page, profile), ctx.timeSeconds);
        } else if (ctx.window.keyPressed(Key::Enter)) {
            // Enter submits the page's one form.
            if (st.page == Page::Home)
                submitSignUp(ctx, st);
            else if (st.page == Page::Password)
                submitPassword(ctx, st);
            else if (st.page == Page::LogIn)
                submitLogin(ctx, st);
        } else if (masked(st.focused)) {
            TextEditOptions typing;
            typing.maxBytes = fieldCap(st.focused);
            // Pasting INTO a masked box is fine; reading one back out is what
            // the mask exists to stop. The caret is pinned to the end on both
            // sides of the edit for the same reason: a selection nobody can
            // see is a keystroke that deletes something without saying so.
            typing.copyable = false;
            st.caret.selection.collapse(value.size());
            editText(ctx.window, value, st.caret, ctx.timeSeconds, typing);
            st.caret.selection.collapse(value.size());
        } else {
            TextEditOptions typing;
            typing.maxBytes = fieldCap(st.focused);
            // Account names are letters, digits and underscore; a pasted emoji
            // is dropped here rather than refused after a round trip.
            typing.asciiOnly = true;
            editText(ctx.window, value, st.caret, ctx.timeSeconds, typing);
        }
    }
    if (st.focused >= 0) ctx.wantsText = true;

    // --- card ---------------------------------------------------------------
    panelCard(canvas, panel, kAccountSkin);
    const double contentX = panel.x + kPad;
    const double contentW = panel.w - kPad * 2;
    text(canvas, "Account", contentX, panel.y + kPad + kHeaderHeight * 0.5, bodyStyle(20.0, kPaper));

    const bool inPanel = panel.contains(mouse);
    bool keepOpen = true;
    const Rect closeRect = closeButtonRect(panel);
    const bool closeHovered = inPanel && closeRect.contains(mouse);
    ui::panelClose(canvas, closeRect, closeHovered);
    if (inPanel && ui::closeButtonHit(panel, ctx.window).contains(mouse) && ctx.released()) {
        keepOpen = false;
    }

    const double contentTop = panel.y + kHeaderHeight + kPad + 10.0;
    const double contentBottom = panel.bottom() - kPad;
    const double viewHeight = std::max(0.0, contentBottom - contentTop);

    scroll_.viewHeight = viewHeight;
    scroll_.contentHeight = st.contentHeight;
    if (inPanel) scroll_.offset -= static_cast<double>(ctx.wheel()) * kWheelStep;
    scroll_.offset -= touchScroll(ctx.window, Rect{panel.x, contentTop, panel.w, viewHeight},
                                  scroll_.maxOffset() > 0);
    scroll_.offset = clamp(scroll_.offset, 0.0, scroll_.maxOffset());

    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(panel.x), static_cast<float>(contentTop),
                static_cast<float>(panel.w), static_cast<float>(viewHeight));
    canvas.clip();

    Painter p{ctx,
              st,
              contentX,
              contentW,
              inPanel && mouse.y >= contentTop && mouse.y <= contentBottom,
              contentTop - scroll_.offset,
              false};
    const double contentStart = p.cy;

    if (!ctx.net.haveSession()) {
        // The strip only offers this card with a session, so this is the
        // mid-game drop: nothing here could be sent.
        p.note("Not connected to the server.", kPaper);
    } else {
        // --- who --------------------------------------------------------------
        text(canvas, "Signed in as", contentX, p.cy + 8.0, bodyStyle(13.0, kNoteFill));
        TextStyle name = bodyStyle(18.0, kPaper);
        const double nameX = contentX + measure("Signed in as ", 13.0);
        text(canvas, profile.username, nameX, p.cy + 8.0, name);
        if (profile.guest) {
            text(canvas, "(guest)", nameX + measure(profile.username + " ", 18.0), p.cy + 8.0,
                 bodyStyle(13.0, kGuestBadge));
        }
        p.cy += 30.0;

        switch (st.page) {
            case Page::Home: {
                if (!st.notice.empty()) p.note(st.notice, kAccent);

                if (profile.guest) {
                    // The sign-up form, right on the home page: it is what a
                    // guest opens this card for.
                    p.heading("Sign Up");
                    p.note("You are playing as a guest. Pick a username to keep this account "
                           "and its progress. It cannot be changed later.");
                    p.field(kUsername, "Username");
                    if (profile.hasPassword) {
                        p.note("This account already has a password; it stays the same.");
                    } else {
                        p.field(kNewPassword, "Password");
                        p.field(kConfirmPassword, "Confirm Password");
                    }
                    // Above the button: an answer below it could sit past the
                    // fold of a card that scrolls.
                    p.answer(st.signup);
                    if (p.button("Create Account", kSignUpFill, kSignUp, st.signup.pending)) {
                        submitSignUp(ctx, st);
                    }
                    p.cy += kSectionGap;
                    p.note("Already have an account?");
                    if (p.choice("Log In", kActionFill, kOpenLogIn)) {
                        openPage(st, Page::LogIn, ctx.timeSeconds);
                    }
                } else {
                    if (!profile.hasPassword) {
                        p.note("This account has no password yet. Set one to log in from "
                               "anywhere.",
                               kGuestBadge);
                        p.cy += 6.0;
                    }
                    if (p.choice(profile.hasPassword ? "Change Password" : "Set Password",
                                 profile.hasPassword ? kActionFill : kSignUpFill, kOpenPassword)) {
                        openPage(st, Page::Password, ctx.timeSeconds);
                    }
                    if (p.choice("Switch Account", kActionFill, kOpenLogIn)) {
                        openPage(st, Page::LogIn, ctx.timeSeconds);
                    }
                }
                p.cy += kSectionGap;

                // --- privacy ------------------------------------------------------
                p.heading("Privacy");
                const bool hidden = st.hidePending ? st.hideWanted : profile.profileHidden;
                if (p.toggle("Hide my profile from other players", hidden)) {
                    ctx.net.requestSetProfileHidden(!hidden);
                    st.hidePending = true;
                    st.hideWanted = !hidden;
                    st.hideUntil = ctx.timeSeconds + kToggleWaitSeconds;
                }
                p.note(hidden ? "Other players who use /profile on you are told your profile is "
                                "private."
                              : "Anyone can use /profile to see your level, stats, loadout and "
                                "inventory.");
                p.cy += kSectionGap;

                // --- leaving ------------------------------------------------------
                // The app does the work -- revoking the account's tokens,
                // forgetting the stored one and going back to the login form.
                // An account with no password asks first: logging out of it is
                // losing it.
                const bool logoutArmed = armedNow(st, kLogOut, ctx.timeSeconds);
                if (p.button(logoutArmed ? "Are you sure?" : "Log Out", kDangerFill, kLogOut, false) &&
                    confirm(st, kLogOut, !profile.hasPassword, ctx.timeSeconds)) {
                    ctx.logoutRequested = true;
                    keepOpen = false;
                }
                if (logoutArmed) {
                    p.note("This account has no password. Logging out loses it.", kGuestBadge);
                }
                break;
            }

            case Page::Password: {
                if (p.back()) openPage(st, Page::Home, ctx.timeSeconds);
                p.heading(profile.hasPassword ? "Change Password" : "Set Password");
                if (!profile.hasPassword) {
                    p.note("Set a password to log in to this account from anywhere.");
                }
                if (profile.hasPassword) p.field(kCurrentPassword, "Current Password");
                p.field(kNewPassword, "New Password");
                p.field(kConfirmPassword, "Confirm New Password");
                p.answer(st.password);
                if (p.button(profile.hasPassword ? "Change Password" : "Set Password", kActionFill,
                             kChangePassword, st.password.pending)) {
                    submitPassword(ctx, st);
                }
                break;
            }

            case Page::LogIn: {
                if (p.back()) openPage(st, Page::Home, ctx.timeSeconds);
                p.heading(profile.guest ? "Log In" : "Switch Account");
                if (!profile.hasPassword) {
                    p.note(profile.guest
                               ? "This guest account is lost when you log in to another. Sign "
                                 "up first to keep it."
                               : "Set a password first, or this account is lost when you "
                                 "switch.",
                           kGuestBadge);
                }
                p.field(kLoginName, "Username");
                p.field(kLoginPassword, "Password");
                p.answer(st.login);
                const bool loginArmed = armedNow(st, kLogIn, ctx.timeSeconds);
                if (p.button(loginArmed ? "Are you sure?" : "Log In",
                             loginArmed ? kDangerFill : kActionFill, kLogIn, st.login.pending)) {
                    submitLogin(ctx, st);
                }
                break;
            }
        }
    }

    st.contentHeight = p.cy - contentStart;
    canvas.restore();

    // A click on the card that no widget took drops the caret, the way
    // clicking off a field does everywhere else. Unlike the settings card, a
    // click outside does not close it: a half-typed password is worth more
    // than the click that would throw it away.
    if (ctx.released() && inPanel && !p.consumed) {
        focusField(st, -1, ctx.timeSeconds);
        st.armed = kNoButton;
    }
    return keepOpen;
}

} // namespace flix
