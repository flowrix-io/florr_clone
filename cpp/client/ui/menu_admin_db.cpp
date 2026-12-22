// The admin database editor: every account, and every table the server keeps
// as raw JSON, as trees an admin can read and change.
//
// Opened only by `/admin db [username]`. It has no strip button and no key:
// the server answers that command with an Open message for a database-flagged
// admin and with nothing for anyone else, so the panel cannot be reached by
// someone it would refuse, and every request it sends is checked again there.
//
// The left column picks a document -- an account, found by name, or a table --
// and the right column is that document as a tree. A value is changed by
// clicking it, typing, and pressing Enter; a field is added with the + on the
// object or array that will hold it, and removed with its x, which asks twice.
// Nothing is changed here first: the request goes out, the server re-reads the
// row through the same parse a restart would, and what comes back is drawn.
// So the tree is always what the database holds, and the line at the foot of
// the card says so when the server stored something other than what was typed.
//
// Any object or array can also be opened as TEXT -- the account's progress
// record, the one the database file keeps under the account's id, from the
// header's Text button, and anything else from its row's. The text is the
// value's JSON in the editor the asset browser uses (code_editor.h); saving it
// sends the text as it was opened beside the text as it stands, and the server
// applies what differs between them (AdminDbOp::Patch). The text is then
// rebuilt from what the server says it stored.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <set>
#include <string>
#include <vector>

#include "client/ui/code_editor.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menus.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "shared/core/json.h"
#include "shared/core/text.h"

namespace flix {

using namespace flix::ui;

namespace {

constexpr double kWidth = 980.0;
constexpr double kHeight = 640.0;
constexpr double kHeaderHeight = 48.0;
constexpr double kFooterHeight = 30.0;
constexpr double kPad = 12.0;
constexpr double kListWidth = 280.0;
constexpr double kTabHeight = 26.0;
constexpr double kFieldHeight = 30.0;
constexpr double kListRow = 32.0;
constexpr double kTreeRow = 24.0;
constexpr double kIndent = 16.0;
constexpr double kDocHeader = 40.0;
constexpr double kWheelStep = 60.0;
constexpr double kScrollbarWidth = 8.0;
/// How long the search box waits after the last keystroke before it asks.
constexpr double kSearchDebounce = 0.3;
/// How long a destructive button stays armed for its second click.
constexpr double kArmSeconds = 3.0;

constexpr std::uint32_t kStringInk = 0xFFE9A8u;
constexpr std::uint32_t kNumberInk = 0xA8E6FFu;
constexpr std::uint32_t kBoolInk = 0xD9BFFFu;
constexpr std::uint32_t kNullInk = 0xBDBDBDu;
constexpr std::uint32_t kAdminInk = 0xFFC94Du;
constexpr std::uint32_t kMutedInk = 0xFF8A80u;
constexpr std::uint32_t kOnlineDot = 0x7DFF7Du;
constexpr std::uint32_t kOfflineDot = 0x8A8A8Au;
constexpr std::uint32_t kOkInk = 0xB9F6A6u;
constexpr std::uint32_t kBadInk = 0xFFB0B0u;

constexpr ChipStyle kChip{0x6C7884u};
constexpr ChipStyle kDangerChip{0xC0504Du};
constexpr ChipStyle kGoChip{0x4CAF50u};

/// What a click landed on.
enum class Act : std::uint8_t {
    None,
    Close,
    TabAccounts,
    TabTables,
    PickAccount,
    PickTable,
    LoadMore,
    Toggle,
    Edit,
    Add,
    AddEntry,
    Remove,
    SaveEdit,
    SaveAdd,
    Password,
    SavePassword,
    CancelPassword,
    SignOut,
    /// A row's Text button: that value, as text.
    OpenText,
    /// The header's: the account's progress record, as text.
    DocText,
    SaveText,
    RevertText,
    CloseText,
};

struct Hit {
    Rect rect;
    Act act = Act::None;
    int index = -1;
};

/// One drawn line of the tree.
struct TreeRow {
    enum class Kind : std::uint8_t { Value, Add, Loading };
    Kind kind = Kind::Value;
    int depth = 0;
    std::string key;
    const net::AdminDbNode* node = nullptr;
    net::AdminDbPath path;
    bool parentIsArray = false;
    /// Shown but not editable: an account's id, name and admin flag, and text
    /// too long to have been sent.
    bool locked = false;
    /// Has no x: the two sections of an account document.
    bool fixed = false;
};

/// Everything the panel keeps between frames.
///
/// At file scope for the reason the guild panel's form is: there is one
/// panel, and menus.h is a header every panel shares.
struct State {
    bool accountsTab = true;
    bool requested = false;

    std::string search;
    TextFieldState searchField;
    /// When the box changed without the list being asked again, or negative.
    double searchChangedAt = -1;

    Scroller list;
    Scroller tree;

    /// Which document the expansion below belongs to.
    bool docSeen = false;
    net::AdminDbScope docScope = net::AdminDbScope::Account;
    std::string docKey;
    std::set<std::string> expanded;

    bool editing = false;
    net::AdminDbPath editPath;
    bool editString = false;
    std::string editText;
    TextFieldState editField;

    bool adding = false;
    net::AdminDbPath addParent;
    bool addToArray = false;
    std::string addKey;
    TextFieldState addKeyField;
    std::string addValue;
    TextFieldState addValueField;

    bool passwording = false;
    std::string password;
    TextFieldState passwordField;

    /// The text view: one value of the open document as JSON.
    bool texting = false;
    net::AdminDbPath textPath;
    /// The value as the text was built from it, compact -- what a save sends
    /// as its base, so the server can tell the admin's changes from the rest.
    std::string textBase;
    CodeEditor textEditor;
    /// AdminDbState::nodeSeq when the text was built.
    std::uint32_t textNodeSeq = 0;
    /// A save is out. Its answer is the Result after resultSeq moves past
    /// `textSaveResult`; a Node landing before it means something was stored.
    bool textSaving = false;
    std::uint32_t textSaveResult = 0;
    std::uint32_t textSaveNode = 0;

    /// The one destructive button waiting for its second click.
    std::string armed;
    double armedAt = -100;

    std::string status;
    bool statusOk = true;
    std::uint32_t seenResult = 0;
    std::uint32_t seenGone = 0;
};

// Read the state of the admin database.
// Time O(1), space O(1).
State& state() {
    static State s;
    return s;
}

/// A path as one string, for the expansion set and the armed button. The
/// separator is a control character no key in the file can hold.
/// Get the path key.
/// Time O(items * bytes), space O(bytes).
std::string pathKey(const net::AdminDbPath& path) {
    std::string out;
    for (const std::string& step : path) {
        out += step;
        out += '\x1f';
    }
    return out;
}

/// The identity a document is remembered under: an account's name in any
/// case, since the server answers with the stored spelling of a typed one.
/// Get the doc identity.
/// Time O(bytes), space O(bytes).
std::string docIdentity(net::AdminDbScope scope, const std::string& key) {
    return scope == net::AdminDbScope::Account ? "a:" + lowerCase(key) : "t:" + key;
}

// Get the display label.
// Time O(1), space O(1).
TextStyle label(double size, std::uint32_t fill = kPaper, Align align = Align::Left) {
    TextStyle style;
    style.size = size;
    style.fill = fill;
    style.strokeWidth = 0;
    style.align = align;
    style.baseline = Baseline::Middle;
    return style;
}

/// A clickable rect, cut down to the part of it inside `view` -- a half
/// scrolled row must not answer below the pane it is drawn in.
/// Clip drawing to the requested area.
/// Time O(1), space O(1).
Rect clipTo(Rect r, Rect view) {
    const double x0 = std::max(r.x, view.x);
    const double y0 = std::max(r.y, view.y);
    const double x1 = std::min(r.right(), view.right());
    const double y1 = std::min(r.bottom(), view.bottom());
    return {x0, y0, std::max(0.0, x1 - x0), std::max(0.0, y1 - y0)};
}

// Clip the canvas.
// Time O(1), space O(1).
void clipCanvas(Canvas& canvas, Rect r) {
    canvas.beginPath();
    canvas.rect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                static_cast<float>(r.h));
    canvas.clip();
}

// Build the dot.
// Time O(1), space O(1).
void dot(Canvas& canvas, double x, double y, double radius, std::uint32_t colour) {
    setFill(canvas, colour);
    canvas.beginPath();
    canvas.arc(static_cast<float>(x), static_cast<float>(y), static_cast<float>(radius), 0.0f,
               static_cast<float>(kTau));
    canvas.fill();
}

/// A small coloured word on a dark pill -- ADMIN, MUTED. Returns its width.
/// Get the badge.
/// Time O(bytes + pixels), space O(bytes + pixels).
double badge(Canvas& canvas, const std::string& word, double x, double cy, std::uint32_t ink) {
    const double width = measure(word, 10.0) + 10.0;
    fillRound(canvas, Rect{x, cy - 8.0, width, 16.0}, 4.0, kInk, 0.35);
    text(canvas, word, x + width * 0.5, cy, label(10.0, ink, Align::Centre));
    return width;
}

/// The disclosure triangle in front of an object or array.
/// Build the disclosure.
/// Time O(1), space O(1).
void disclosure(Canvas& canvas, double x, double cy, bool open) {
    setFill(canvas, kPaper, 0.85);
    canvas.beginPath();
    if (open) {
        canvas.moveTo(static_cast<float>(x - 4.0), static_cast<float>(cy - 2.5));
        canvas.lineTo(static_cast<float>(x + 4.0), static_cast<float>(cy - 2.5));
        canvas.lineTo(static_cast<float>(x), static_cast<float>(cy + 3.5));
    } else {
        canvas.moveTo(static_cast<float>(x - 2.5), static_cast<float>(cy - 4.0));
        canvas.lineTo(static_cast<float>(x + 3.5), static_cast<float>(cy));
        canvas.lineTo(static_cast<float>(x - 2.5), static_cast<float>(cy + 4.0));
    }
    canvas.closePath();
    canvas.fill();
}

// Get the value ink.
// Time O(1), space O(1).
std::uint32_t valueInk(const net::AdminDbNode& node) {
    switch (node.type) {
        case Json::Type::String:
            return kStringInk;
        case Json::Type::Number:
            return kNumberInk;
        case Json::Type::Bool:
            return kBoolInk;
        case Json::Type::Null:
            return kNullInk;
        case Json::Type::Array:
        case Json::Type::Object:
            break;
    }
    return kNullInk;
}

/// How a value reads in its row. Strings keep their quotes, so "12" and 12
/// cannot be mistaken for one another.
/// Format the value text.
/// Time O(digits * bytes + nodes * log fields), space O(bytes + depth).
std::string valueText(const net::AdminDbNode& node) {
    switch (node.type) {
        case Json::Type::String:
            if (node.unloaded) return "(" + withSeparators(node.size) + " bytes of text)";
            return jsonEscape(node.text);
        case Json::Type::Array:
            return "[" + withSeparators(node.size) + (node.size == 1 ? " item]" : " items]");
        case Json::Type::Object:
            return "{" + withSeparators(node.size) + (node.size == 1 ? " field}" : " fields}");
        case Json::Type::Null:
        case Json::Type::Bool:
        case Json::Type::Number:
            break;
    }
    return net::adminDbScalarText(node);
}

/// "1 entry", "3 items": a table's size the way its kind counts it.
/// Format the entries text.
/// Time O(digits * bytes), space O(bytes).
std::string entriesText(std::uint32_t count, bool isArray) {
    const char* noun =
        isArray ? (count == 1 ? " item" : " items") : (count == 1 ? " entry" : " entries");
    return withSeparators(count) + noun;
}

/// A timestamp's date, for a number that is plainly one: a key that names a
/// moment ("createdAt", "timestamp") holding Unix millis in this century.
/// Empty for anything else -- a guess shown as fact would be worse than none.
/// Get the timestamp hint.
/// Time O(bytes), space O(bytes).
std::string timestampHint(const std::string& key, const net::AdminDbNode& node) {
    if (node.type != Json::Type::Number) return {};
    const bool named =
        key == "timestamp" || (key.size() > 2 && key.compare(key.size() - 2, 2, "At") == 0);
    if (!named || node.number < 1.0e12 || node.number >= 4.1e12) return {};
    const std::time_t seconds = static_cast<std::time_t>(node.number / 1000.0);
    std::tm utc{};
    if (gmtime_r(&seconds, &utc) == nullptr) return {};
    char buffer[32];
    std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M UTC", &utc);
    return buffer;
}

// Combine the nested entries into one list.
// Time O(n^3 + T), space O(bytes + children + depth) (including pathKey()).
void flatten(const net::AdminDbNode& node, net::AdminDbPath& path, int depth, const State& s,
             bool accountDoc, std::vector<TreeRow>& out) {
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        const net::AdminDbNode& child = node.children[i];
        path.push_back(node.keys[i]);
        TreeRow row;
        row.depth = depth;
        row.key = node.keys[i];
        row.node = &child;
        row.path = path;
        row.parentIsArray = node.type == Json::Type::Array;
        row.fixed = accountDoc && depth == 0;
        // The server refuses all three of these whatever the panel sends;
        // drawing them read-only only saves the admin the round trip.
        row.locked = (child.type == Json::Type::String && child.unloaded) ||
                     (accountDoc && path.size() == 2 && path[0] == "account" &&
                      (path[1] == "id" || path[1] == "username" || path[1] == "admin"));
        out.push_back(row);
        if (child.container() && s.expanded.count(pathKey(path)) != 0) {
            if (s.adding && s.addParent == path) {
                TreeRow add;
                add.kind = TreeRow::Kind::Add;
                add.depth = depth + 1;
                add.path = path;
                out.push_back(add);
            }
            if (child.unloaded) {
                TreeRow loading;
                loading.kind = TreeRow::Kind::Loading;
                loading.depth = depth + 1;
                out.push_back(loading);
            } else {
                flatten(child, path, depth + 1, s, accountDoc, out);
            }
        }
        path.pop_back();
    }
}

// Set the status.
// Time O(bytes), space O(bytes).
void setStatus(State& s, const std::string& message, bool ok) {
    s.status = message;
    s.statusOk = ok;
}

// Cancel the edits.
// Time O(1), space O(1).
void cancelEdits(State& s) {
    s.editing = false;
    s.editField.blur();
    s.adding = false;
    s.addKeyField.blur();
    s.addValueField.blur();
}

/// Arms `what`, or reports that it was already armed -- the second click.
/// Confirm the armed.
/// Time O(bytes), space O(bytes).
bool confirmArmed(State& s, const std::string& what, double now) {
    if (s.armed == what && now - s.armedAt <= kArmSeconds) {
        s.armed.clear();
        return true;
    }
    s.armed = what;
    s.armedAt = now;
    return false;
}

// Check whether the admin database is armed.
// Time O(bytes), space O(1).
bool isArmed(const State& s, const std::string& what, double now) {
    return s.armed == what && now - s.armedAt <= kArmSeconds;
}

// Start the edit.
// Time O(bytes + nodes * log fields), space O(bytes + depth).
void startEdit(State& s, const TreeRow& row, double now) {
    cancelEdits(s);
    s.editing = true;
    s.editPath = row.path;
    s.editString = row.node->type == Json::Type::String;
    s.editText = net::adminDbScalarText(*row.node);
    s.editField.focus(s.editText, now);
}

// Start the add.
// Time O(bytes * log strings + items * bytes), space O(bytes).
void startAdd(State& s, const net::AdminDbPath& parent, bool toArray, double now) {
    cancelEdits(s);
    s.adding = true;
    s.addParent = parent;
    s.addToArray = toArray;
    s.addKey.clear();
    s.addValue.clear();
    if (toArray)
        s.addValueField.focusAtEnd(s.addValue, now);
    else
        s.addKeyField.focusAtEnd(s.addKey, now);
    s.expanded.insert(pathKey(parent));
}

// Commit the edit.
// Time O(n^2), space O(bytes + depth).
void commitEdit(State& s, NetClient& net) {
    std::string json;
    if (s.editString) {
        // A string field takes the text as typed: quoting it is the panel's
        // job, and an admin fixing a name should not have to escape it.
        json = jsonEscape(s.editText);
    } else {
        json = trimmed(s.editText);
        Json probe;
        std::string error;
        if (!Json::parse(json, probe, error)) {
            setStatus(s,
                      "That is not a valid value. Numbers, true, false and null are typed "
                      "bare; text goes in \"quotes\".",
                      false);
            return;
        }
    }
    net.adminDbSet(s.editPath, json);
    s.editing = false;
    s.editField.blur();
}

// Commit the add.
// Time O(n^2), space O(bytes + depth).
void commitAdd(State& s, NetClient& net) {
    const std::string key = trimmed(s.addKey);
    if (!s.addToArray && key.empty()) {
        setStatus(s, "Give the new field a name.", false);
        return;
    }
    const std::string typed = trimmed(s.addValue);
    if (typed.empty()) {
        setStatus(s, "Type a value: a number, true, false, null, text, {} or [].", false);
        return;
    }
    // Anything that parses is taken as JSON; anything else is text. So 12 is
    // a number, "12" is text, {} is an empty object, and hello is "hello".
    Json probe;
    std::string error;
    const std::string json = Json::parse(typed, probe, error) ? typed : jsonEscape(typed);
    net::AdminDbPath path = s.addParent;
    path.push_back(s.addToArray ? std::string("-") : key);
    net.adminDbSet(path, json);
    s.adding = false;
    s.addKeyField.blur();
    s.addValueField.blur();
}

/// The value at `path` as JSON, or false when the panel does not hold all of
/// it -- see adminDbNodeJson.
/// Look up the value at the given position.
/// Time O(T), space O(S) (including find() and adminDbNodeJson()).
bool valueAt(const AdminDbState& db, const net::AdminDbPath& path, Json& out) {
    const net::AdminDbNode* node = const_cast<net::AdminDbNode&>(db.root).find(path);
    return node != nullptr && net::adminDbNodeJson(*node, out);
}

/// Whether a row's value can be opened as text: a container, and every part
/// of it sent.
/// Check whether text input is allowed.
/// Time O(children + T), space O(depth).
bool textable(const net::AdminDbNode& node) {
    if (node.unloaded) return false;
    for (const net::AdminDbNode& child : node.children) {
        if (!textable(child)) return false;
    }
    return true;
}

/// Where the text view's value sits in the database FILE, as its keys read
/// there: an account's progress record is filed under the account's id in
/// `players`, its row under its name in `users`.
/// Get the file location.
/// Time O(n^3), space O(bytes).
std::string fileLocation(const AdminDbState& db, const net::AdminDbPath& path) {
    std::string out;
    std::size_t from = 0;
    if (db.scope == net::AdminDbScope::Account && !path.empty()) {
        const bool progress = path[0] == "progress";
        std::string filedAs = db.key;
        if (progress) {
            const net::AdminDbNode* id = const_cast<net::AdminDbNode&>(db.root).find({"account", "id"});
            filedAs = id != nullptr && id->type == Json::Type::String ? id->text : "?";
        }
        out = std::string(progress ? "players" : "users") + " \xE2\x80\xBA " + jsonEscape(filedAs);
        from = 1;
    } else {
        out = db.key;
    }
    for (std::size_t i = from; i < path.size(); ++i)
        out += " \xE2\x80\xBA " + path[i];
    return out;
}

// Open the text.
// Time O(bytes + T), space O(bytes + S).
void openText(State& s, const AdminDbState& db, const net::AdminDbPath& path, double now) {
    Json value;
    if (!valueAt(db, path, value)) {
        setStatus(s, "Part of that was too long to send, so it cannot be shown as text.", false);
        return;
    }
    cancelEdits(s);
    s.passwording = false;
    s.passwordField.blur();
    s.texting = true;
    s.textPath = path;
    s.textBase = value.dump();
    s.textEditor.load(value.dump(2), assets::Syntax::Json);
    s.textEditor.focusAtStart(now);
    s.textNodeSeq = db.nodeSeq;
    s.textSaving = false;
}

/// Builds the text again from what the panel holds now, keeping the view.
/// Reload the text.
/// Time O(bytes + T), space O(bytes + S).
void reloadText(State& s, const AdminDbState& db) {
    Json value;
    s.textNodeSeq = db.nodeSeq;
    if (!valueAt(db, s.textPath, value)) return;
    s.textBase = value.dump();
    s.textEditor.reload(value.dump(2));
}

// Close the text.
// Time O(1), space O(1).
void closeText(State& s) {
    s.texting = false;
    s.textSaving = false;
    s.textEditor.blur();
}

// Save the text.
// Time O(bytes + T), space O(bytes + S).
void saveText(State& s, AdminDbState& db, NetClient& net) {
    if (s.textSaving) return;
    Json edited;
    std::string error;
    if (!Json::parse(s.textEditor.text(), edited, error)) {
        // "at offset 1234" is no help in a page of text; a line is.
        const std::size_t at = error.rfind(" at offset ");
        if (at != std::string::npos) {
            const std::size_t offset = std::min<std::size_t>(
                std::strtoull(error.c_str() + at + 11, nullptr, 10), s.textEditor.text().size());
            const std::string& text = s.textEditor.text();
            const std::size_t line = static_cast<std::size_t>(
                std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(offset), '\n'));
            error = error.substr(0, at) + " on line " + std::to_string(line + 1);
        }
        setStatus(s, "Not saved: that is not valid JSON -- " + error + ".", false);
        return;
    }
    const bool ordered =
        db.scope == net::AdminDbScope::Account && net::orderAdminDbInventory(edited, s.textPath);
    const std::string compact = edited.dump();
    if (compact == s.textBase) {
        if (ordered) {
            s.textEditor.reload(edited.dump(2));
            setStatus(s, "Inventory sorted by rarity.", true);
            return;
        }
        setStatus(s, "Nothing to save: the text holds what it was opened with.", true);
        return;
    }
    if (!net.adminDbPatch(s.textPath, s.textBase, compact)) {
        setStatus(s,
                  "Too large to save in one go (" +
                      withSeparators(static_cast<double>(compact.size() / 1024)) +
                      " KB). Open a smaller part of it as text.",
                  false);
        return;
    }
    s.textSaving = true;
    s.textSaveResult = db.resultSeq;
    s.textSaveNode = db.nodeSeq;
    setStatus(s, "Saving...", true);
}

/// The right column while it shows text: where the value is filed in the
/// database file, its buttons, and the editor. A press outside `keepFocus`
/// takes the caret.
/// Update the text view.
/// Time O(bytes + T), space O(bytes + S).
void textView(MenuContext& ctx, State& s, AdminDbState& db, NetClient& net, Rect area, Rect keepFocus,
              std::vector<Hit>& regions) {
    Canvas& canvas = ctx.canvas;
    const Vec2 mouse = ctx.mouse();
    const double now = ctx.timeSeconds;
    const Rect toolbar{area.x + 10.0, area.y, area.w - 20.0, 34.0};
    const Rect box{area.x + 6.0, toolbar.bottom(), area.w - 12.0,
                   area.bottom() - 6.0 - toolbar.bottom()};

    // Input first, against this frame's layout, as the asset browser does.
    const CodeEditor::Layout layout = s.textEditor.layout(box);
    if (s.textEditor.update(ctx, layout, keepFocus).saveRequested) saveText(s, db, net);

    const double cy = toolbar.y + toolbar.h * 0.5;
    double bx = toolbar.right();
    // Run the selected action.
    // Callback time O(bytes + pixels), space O(bytes + pixels) (amortized).
    const auto action = [&](const std::string& caption, Act act, ChipStyle style, double w,
                            bool enabled = true) {
        const Rect r{bx - w, cy - 12.0, w, 24.0};
        style.textSize = 12.0;
        style.enabled = enabled;
        chip(canvas, r, caption, enabled && r.contains(mouse), style);
        if (enabled) regions.push_back({r, act, -1});
        bx -= w + 6.0;
    };
    const bool dirty = s.textEditor.dirty();
    const bool closeArmed = isArmed(s, "text-close", now);
    action(closeArmed ? "Discard?" : "Close", Act::CloseText, closeArmed ? kDangerChip : kChip,
           closeArmed ? 70.0 : 54.0);
    const bool revertArmed = isArmed(s, "text-revert", now);
    action(revertArmed ? "Sure?" : "Revert", Act::RevertText, revertArmed ? kDangerChip : kChip, 62.0,
           dirty || revertArmed);
    action(s.textSaving ? "Saving" : "Save", Act::SaveText, kGoChip, 60.0, dirty && !s.textSaving);

    double x = toolbar.x;
    const std::string where =
        ellipsize(fileLocation(db, s.textPath), 14.0, std::max(40.0, bx - x - 90.0));
    text(canvas, where, x, cy, label(14.0));
    x += measure(where, 14.0) + 10.0;
    if (dirty) badge(canvas, "MODIFIED", x, cy, kAdminInk);

    s.textEditor.draw(canvas, layout, mouse, now);
}

} // namespace

// Get the preferred width.
// Time O(1), space O(1).
double AdminDbPanel::preferredWidth() {
    return kWidth;
}
// Get the preferred height.
// Time O(1), space O(1).
double AdminDbPanel::preferredHeight() {
    return kHeight;
}

// Reset the database panel.
// Time O(1), space O(1).
void AdminDbPanel::reset() {
    State& s = state();
    // The search and the open document survive a close and reopen: an admin
    // who closed the card to look at the world comes back to where they were.
    // Only what is mid-gesture goes.
    s.requested = false;
    s.searchField.blur();
    cancelEdits(s);
    s.passwording = false;
    s.passwordField.blur();
    s.textEditor.blur();
    s.armed.clear();
}

// Render the database panel.
// Time O(n^2 log n + T), space O(n + S) (amortized).
bool AdminDbPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    const double now = ctx.timeSeconds;
    NetClient& net = ctx.net;
    AdminDbState& db = net.adminDb();
    State& s = state();

    // -- what the server said since last frame -------------------------------

    if (!db.openUsername.empty()) {
        // `/admin db <name>`: find the account and open it.
        s.accountsTab = true;
        s.search = db.openUsername;
        s.searchChangedAt = -1;
        net.adminDbList(s.search, 0);
        net.adminDbOpen(net::AdminDbScope::Account, db.openUsername);
        db.openUsername.clear();
        s.requested = true;
        net.adminDbTables();
    }
    if (!s.requested) {
        s.requested = true;
        net.adminDbList(s.search, 0);
        net.adminDbTables();
    }
    if (db.resultSeq != s.seenResult) {
        s.seenResult = db.resultSeq;
        setStatus(s, db.resultMessage, db.resultOk);
    }
    if (db.goneSeq != s.seenGone) {
        // A document was deleted: the list it was in is out of date.
        s.seenGone = db.goneSeq;
        net.adminDbList(s.search, 0);
        net.adminDbTables();
    }
    if (s.searchChangedAt >= 0 && now - s.searchChangedAt >= kSearchDebounce) {
        s.searchChangedAt = -1;
        net.adminDbList(s.search, 0);
        s.list.offset = 0;
    }
    // A new document starts collapsed, but for the two halves of an account,
    // which are what anyone opening one has come to read.
    const std::string identity = db.documentOpen ? docIdentity(db.scope, db.key) : std::string();
    if (identity != (s.docSeen ? docIdentity(s.docScope, s.docKey) : std::string())) {
        s.docSeen = db.documentOpen;
        s.docScope = db.scope;
        s.docKey = db.key;
        s.expanded.clear();
        if (db.scope == net::AdminDbScope::Account) {
            s.expanded.insert(pathKey({"account"}));
            s.expanded.insert(pathKey({"progress"}));
        }
        s.tree.offset = 0;
        cancelEdits(s);
        s.passwording = false;
        s.armed.clear();
        closeText(s);
    }
    if (s.texting && s.textSaving && db.resultSeq != s.textSaveResult) {
        // A Node ahead of the Result is the server re-sending what it stored;
        // the text is rebuilt from that. A refusal sends no Node, and the
        // admin's text is left for them to fix.
        s.textSaving = false;
        if (db.resultOk || db.nodeSeq != s.textSaveNode) reloadText(s, db);
    } else if (s.texting && !s.textSaving && db.nodeSeq != s.textNodeSeq && !s.textEditor.dirty()) {
        reloadText(s, db);
    }
    if (s.texting && db.loaded && const_cast<net::AdminDbNode&>(db.root).find(s.textPath) == nullptr) {
        closeText(s);
        setStatus(s, "What the text view had open is no longer there.", false);
    }
    if (!s.armed.empty() && now - s.armedAt > kArmSeconds) s.armed.clear();

    // -- geometry ------------------------------------------------------------

    const double bodyTop = panel.y + kHeaderHeight;
    const double footerTop = panel.bottom() - kFooterHeight;
    const Rect left{panel.x + kPad, bodyTop, kListWidth, footerTop - bodyTop - 6.0};
    const Rect right{left.right() + kPad, bodyTop, panel.right() - kPad - (left.right() + kPad),
                     left.h};

    std::vector<Hit> regions;
    // Register the input region.
    // Callback time O(1), space O(1) (amortized).
    const auto addRegion = [&](Rect r, Act act, int index = -1) {
        if (r.w > 0 && r.h > 0) regions.push_back({r, act, index});
    };

    panelCard(canvas, panel, kAdminDbSkin);
    TextStyle heading;
    heading.size = 22.0;
    heading.fill = kPaper;
    heading.baseline = Baseline::Top;
    heading.roundJoin = true;
    text(canvas, "Database", panel.x + 16.0, panel.y + 12.0, heading);
    text(canvas, "admin only - edits are saved at once", panel.x + 140.0, panel.y + 25.0,
         label(12.0, kPaper));

    const Rect closeRect = closeButtonRect(panel);
    panelClose(canvas, closeRect, closeRect.contains(mouse));
    addRegion(closeRect, Act::Close);

    // -- the left column: tabs, search, list ---------------------------------

    const double tabW = (left.w - 6.0) * 0.5;
    const Rect accountsTab{left.x, left.y, tabW, kTabHeight};
    const Rect tablesTab{left.x + tabW + 6.0, left.y, tabW, kTabHeight};
    {
        ChipStyle on = kChip;
        on.fill = 0x8A98A6u;
        chip(canvas, accountsTab, "Accounts", accountsTab.contains(mouse), s.accountsTab ? on : kChip);
        chip(canvas, tablesTab, "Tables", tablesTab.contains(mouse), s.accountsTab ? kChip : on);
        addRegion(accountsTab, Act::TabAccounts);
        addRegion(tablesTab, Act::TabTables);
    }

    double listTop = accountsTab.bottom() + 8.0;
    const Rect searchRect{left.x, listTop, left.w, kFieldHeight};
    if (s.accountsTab) {
        inputField(canvas, searchRect, s.search, "Name or id, rose>=10, loadout:rose",
                   s.searchField.focused, now, &s.searchField);
        listTop = searchRect.bottom() + 6.0;
        if (!db.listError.empty() && !db.listPending) {
            text(canvas, ellipsize(db.listError, 12.0, left.w - 4.0), left.x + 2.0, listTop + 7.0,
                 label(12.0, kBadInk));
        } else {
            const std::string counted = db.listPending && db.accounts.empty()
                                            ? std::string("Searching...")
                                            : withSeparators(db.accounts.size()) + " of " +
                                                  withSeparators(db.listTotal) +
                                                  (db.listTotal == 1 ? " account" : " accounts");
            text(canvas, counted, left.x + 2.0, listTop + 7.0, label(12.0, kPaper));
        }
        listTop += 18.0;
    }
    const Rect listView{left.x, listTop, left.w, std::max(0.0, left.bottom() - listTop)};
    fillRound(canvas, listView, 6.0, kInk, 0.16);

    {
        const int rowCount = s.accountsTab ? static_cast<int>(db.accounts.size()) +
                                                 (db.accounts.size() < db.listTotal ? 1 : 0)
                                           : static_cast<int>(db.tables.size());
        s.list.contentHeight = rowCount * kListRow + 8.0;
        s.list.viewHeight = listView.h;
        if (listView.contains(mouse)) s.list.offset -= ctx.wheel() * kWheelStep;
        s.list.offset -= touchScroll(ctx.window, listView, s.list.maxOffset() > 0);
        s.list.offset = clamp(s.list.offset, 0.0, s.list.maxOffset());

        canvas.save();
        clipCanvas(canvas, listView);
        const double rowW = listView.w - 8.0 - kScrollbarWidth;
        double y = listView.y + 4.0 - s.list.offset;
        for (int i = 0; i < rowCount; ++i, y += kListRow) {
            const Rect row{listView.x + 4.0, y, rowW, kListRow - 4.0};
            if (row.bottom() < listView.y || row.y > listView.bottom()) continue;
            const bool hovered = clipTo(row, listView).contains(mouse);
            const double cy = row.y + row.h * 0.5;

            if (s.accountsTab && i == static_cast<int>(db.accounts.size())) {
                fillRound(canvas, row, 5.0, kPaper, hovered ? 0.18 : 0.08);
                const std::uint32_t remaining =
                    db.listTotal - static_cast<std::uint32_t>(db.accounts.size());
                text(canvas,
                     db.listPending ? "Loading..." : "Load more (" + withSeparators(remaining) + ")",
                     row.x + row.w * 0.5, cy, label(13.0, kPaper, Align::Centre));
                addRegion(clipTo(row, listView), Act::LoadMore);
                continue;
            }

            bool selected = false;
            if (s.accountsTab) {
                const AdminDbAccountRow& account = db.accounts[static_cast<std::size_t>(i)];
                selected = db.documentOpen && db.scope == net::AdminDbScope::Account &&
                           lowerCase(db.key) == lowerCase(account.username);
                fillRound(canvas, row, 5.0, kPaper, selected ? 0.3 : hovered ? 0.16 : 0.07);
                dot(canvas, row.x + 11.0, cy, 4.5,
                    (account.flags & net::AdminDbOnline) != 0 ? kOnlineDot : kOfflineDot);
                double badgesW = 0;
                const std::string level = "Lv " + std::to_string(account.level);
                const double levelW = measure(level, 12.0);
                double bx = row.right() - 8.0 - levelW;
                if ((account.flags & net::AdminDbMuted) != 0) {
                    const double w = measure("MUTED", 10.0) + 10.0;
                    bx -= w + 4.0;
                    badge(canvas, "MUTED", bx, cy, kMutedInk);
                    badgesW += w + 4.0;
                }
                if ((account.flags & net::AdminDbIsAdmin) != 0) {
                    const double w = measure("ADMIN", 10.0) + 10.0;
                    bx -= w + 4.0;
                    badge(canvas, "ADMIN", bx, cy, kAdminInk);
                    badgesW += w + 4.0;
                }
                text(canvas, level, row.right() - 8.0, cy, label(12.0, kPaper, Align::Right));
                double noteW = 0;
                if (!account.note.empty()) {
                    // The name first: the note has what the name leaves, and
                    // never less than a quarter of the row.
                    const double room =
                        row.w - 30.0 - levelW - badgesW - 12.0 - measure(account.username, 13.0) - 6.0;
                    const std::string note =
                        ellipsize(account.note, 12.0, std::max(room, row.w * 0.25));
                    text(canvas, note, bx - 6.0, cy, label(12.0, kNumberInk, Align::Right));
                    noteW = measure(note, 12.0) + 6.0;
                }
                const double nameW = row.w - 30.0 - levelW - badgesW - noteW - 12.0;
                text(canvas, ellipsize(account.username, 13.0, nameW), row.x + 22.0, cy, label(13.0));
                addRegion(clipTo(row, listView), Act::PickAccount, i);
            } else {
                const AdminDbTableRow& table = db.tables[static_cast<std::size_t>(i)];
                selected =
                    db.documentOpen && db.scope == net::AdminDbScope::Table && db.key == table.name;
                fillRound(canvas, row, 5.0, kPaper, selected ? 0.3 : hovered ? 0.16 : 0.07);
                const std::string count = entriesText(table.entries, table.isArray);
                text(canvas, count, row.right() - 8.0, cy, label(12.0, kPaper, Align::Right));
                text(canvas, ellipsize(table.name, 13.0, row.w - 24.0 - measure(count, 12.0)),
                     row.x + 10.0, cy, label(13.0));
                addRegion(clipTo(row, listView), Act::PickTable, i);
            }
        }
        if (rowCount == 0) {
            const std::string empty = s.accountsTab ? (db.listPending ? "" : "No accounts match.")
                                                    : "The database has no other tables.";
            text(canvas, empty, listView.x + listView.w * 0.5, listView.y + 24.0,
                 label(13.0, kPaper, Align::Centre));
        }
        canvas.restore();
        scrollbar(canvas, Rect{listView.x, listView.y + 4.0, listView.w - 2.0, listView.h - 13.0},
                  s.list.contentHeight, s.list.offset, kAdminDbSkin.accent, kScrollbarWidth);
    }

    // -- the right column: the open document ---------------------------------

    fillRound(canvas, right, 6.0, kInk, 0.16);
    const bool accountDoc = db.documentOpen && db.scope == net::AdminDbScope::Account;
    Rect passwordRect{};
    std::vector<TreeRow> rows;
    Rect treeView{};

    if (!db.documentOpen) {
        text(canvas, "Pick an account or a table on the left.", right.x + right.w * 0.5,
             right.y + right.h * 0.5, label(15.0, kPaper, Align::Centre));
    } else {
        // The header: what is open, and what can be done to it as a whole.
        const double hy = right.y + kDocHeader * 0.5 + 2.0;
        TextStyle name = label(18.0);
        name.roundJoin = true;
        double hx = right.x + 12.0;
        if (accountDoc) {
            dot(canvas, hx + 5.0, hy, 5.0,
                (db.flags & net::AdminDbOnline) != 0 ? kOnlineDot : kOfflineDot);
            hx += 16.0;
        }
        const double actionsW = accountDoc ? 2 * 92.0 + 70.0 + 12.0 : 100.0;
        const std::string title = ellipsize(db.key, 18.0, right.w - actionsW - 160.0);
        text(canvas, title, hx, hy, name);
        hx += measure(title, 18.0) + 10.0;
        if (accountDoc) {
            if ((db.flags & net::AdminDbIsAdmin) != 0)
                hx += badge(canvas, "ADMIN", hx, hy, kAdminInk) + 4.0;
            if ((db.flags & net::AdminDbMuted) != 0)
                hx += badge(canvas, "MUTED", hx, hy, kMutedInk) + 4.0;
            text(canvas, (db.flags & net::AdminDbOnline) != 0 ? "online" : "offline", hx, hy,
                 label(12.0, kPaper));

            double bx = right.right() - 10.0;
            // Run the selected action.
            // Callback time O(bytes + pixels), space O(bytes + pixels).
            const auto action = [&](const std::string& caption, Act act, const ChipStyle& style,
                                    double w = 92.0) {
                const Rect r{bx - w, hy - 13.0, w, 26.0};
                chip(canvas, r, caption, r.contains(mouse), style);
                addRegion(r, act);
                bx -= w + 6.0;
            };
            const bool signOutArmed = isArmed(s, "account-signout", now);
            action(signOutArmed ? "Sure?" : "Sign out", Act::SignOut,
                   signOutArmed ? kDangerChip : kChip);
            action("Password", Act::Password, kChip);
            // The progress record: the part of an account the file keeps
            // under its id, and the part an admin types out most.
            if (!s.texting) action("Text", Act::DocText, kChip, 70.0);
        } else if (s.texting) {
            if (db.loaded) {
                text(canvas, entriesText(db.root.size, db.root.type == Json::Type::Array), hx, hy,
                     label(12.0, kPaper));
            }
        } else {
            const AdminDbTableRow* table = nullptr;
            for (const AdminDbTableRow& t : db.tables) {
                if (t.name == db.key) table = &t;
            }
            if (db.loaded) {
                text(canvas, entriesText(db.root.size, db.root.type == Json::Type::Array), hx, hy,
                     label(12.0, kPaper));
            }
            const Rect add{right.right() - 10.0 - 100.0, hy - 13.0, 100.0, 26.0};
            chip(canvas, add, "+ Entry", add.contains(mouse), kGoChip);
            addRegion(add, Act::AddEntry, table != nullptr && table->isArray ? 1 : 0);
        }

        double treeTop = right.y + kDocHeader + 4.0;
        if (accountDoc && s.passwording) {
            // Set password: its own row, because it is not a field of the
            // document -- the hash is not shown, and the action does more than
            // store it.
            const double py = treeTop + 2.0;
            text(canvas, "New password", right.x + 12.0, py + 14.0, label(13.0));
            passwordRect = Rect{right.x + 112.0, py, 240.0, 28.0};
            inputField(canvas, passwordRect, s.password, "8 characters or more",
                       s.passwordField.focused, now, &s.passwordField);
            const Rect set{passwordRect.right() + 8.0, py + 1.0, 64.0, 26.0};
            const Rect cancel{set.right() + 6.0, py + 1.0, 70.0, 26.0};
            chip(canvas, set, "Set", set.contains(mouse), kGoChip);
            chip(canvas, cancel, "Cancel", cancel.contains(mouse), kChip);
            addRegion(set, Act::SavePassword);
            addRegion(cancel, Act::CancelPassword);
            treeTop += 36.0;
        }

        setFill(canvas, kPaper, 0.12);
        canvas.fillRect(static_cast<float>(right.x + 8.0), static_cast<float>(treeTop - 3.0),
                        static_cast<float>(right.w - 16.0), 1.0f);
        if (s.texting) {
            textView(ctx, s, db, net, Rect{right.x, treeTop, right.w, right.bottom() - treeTop}, right,
                     regions);
        } else {
            treeView = Rect{right.x + 4.0, treeTop, right.w - 8.0, right.bottom() - 4.0 - treeTop};

            if (!db.loaded) {
                text(canvas, "Loading...", treeView.x + treeView.w * 0.5, treeView.y + 30.0,
                     label(14.0, kPaper, Align::Centre));
            } else {
                net::AdminDbPath path;
                if (s.adding && s.addParent.empty()) {
                    TreeRow add;
                    add.kind = TreeRow::Kind::Add;
                    rows.push_back(add);
                }
                flatten(db.root, path, 0, s, accountDoc, rows);
                if (rows.empty()) {
                    text(canvas, "Empty.", treeView.x + treeView.w * 0.5, treeView.y + 30.0,
                         label(14.0, kPaper, Align::Centre));
                }
            }

            s.tree.contentHeight = static_cast<double>(rows.size()) * kTreeRow + 8.0;
            s.tree.viewHeight = treeView.h;
            if (treeView.contains(mouse)) s.tree.offset -= ctx.wheel() * kWheelStep;
            s.tree.offset -= touchScroll(ctx.window, treeView, s.tree.maxOffset() > 0);
            s.tree.offset = clamp(s.tree.offset, 0.0, s.tree.maxOffset());

            canvas.save();
            clipCanvas(canvas, treeView);
            const double rowRight = treeView.right() - kScrollbarWidth - 6.0;
            double y = treeView.y + 4.0 - s.tree.offset;
            for (std::size_t i = 0; i < rows.size(); ++i, y += kTreeRow) {
                const TreeRow& row = rows[i];
                const Rect rowRect{treeView.x + 2.0, y, rowRight - treeView.x - 2.0, kTreeRow};
                if (rowRect.bottom() < treeView.y || rowRect.y > treeView.bottom()) continue;
                const double cy = y + kTreeRow * 0.5;
                const double x0 = treeView.x + 10.0 + row.depth * kIndent;
                const bool hovered = clipTo(rowRect, treeView).contains(mouse);

                if (row.kind == TreeRow::Kind::Loading) {
                    text(canvas, "Loading...", x0 + 12.0, cy, label(12.0, kNullInk));
                    continue;
                }
                if (row.kind == TreeRow::Kind::Add) {
                    fillRound(canvas, Rect{rowRect.x, rowRect.y + 1.0, rowRect.w, rowRect.h - 2.0}, 4.0,
                              kPaper, 0.12);
                    double fx = x0 + 12.0;
                    if (!s.addToArray) {
                        const Rect keyRect{fx, y + 2.0, 150.0, kTreeRow - 4.0};
                        inputField(canvas, keyRect, s.addKey, "name", s.addKeyField.focused, now,
                                   &s.addKeyField);
                        trackTextMouse(ctx.window, s.addKeyField, keyRect,
                                       inputFieldRun(keyRect, s.addKey, s.addKeyField), s.addKey, now);
                        fx = keyRect.right() + 6.0;
                    }
                    const Rect save{rowRight - 56.0, y + 3.0, 52.0, kTreeRow - 6.0};
                    const Rect valueRect{fx, y + 2.0, std::max(60.0, save.x - 6.0 - fx),
                                         kTreeRow - 4.0};
                    inputField(canvas, valueRect, s.addValue, "value", s.addValueField.focused, now,
                               &s.addValueField);
                    trackTextMouse(ctx.window, s.addValueField, valueRect,
                                   inputFieldRun(valueRect, s.addValue, s.addValueField), s.addValue,
                                   now);
                    ChipStyle small = kGoChip;
                    small.textSize = 12.0;
                    chip(canvas, save, "Add", save.contains(mouse), small);
                    addRegion(clipTo(save, treeView), Act::SaveAdd);
                    continue;
                }

                const net::AdminDbNode& node = *row.node;
                const bool editingThis = s.editing && s.editPath == row.path;
                if (hovered || editingThis) {
                    fillRound(canvas, rowRect, 4.0, kPaper, 0.09);
                }
                const bool container = node.container();
                const bool open = container && s.expanded.count(pathKey(row.path)) != 0;
                if (container) disclosure(canvas, x0 + 4.0, cy, open);

                const std::string keyText = row.parentIsArray ? "[" + row.key + "]" : row.key;
                const double keyX = x0 + 12.0;
                const double keyMax = std::max(40.0, (rowRight - keyX) * 0.45);
                const std::string shownKey = ellipsize(keyText, 13.0, keyMax);
                text(canvas, shownKey, keyX, cy, label(13.0, row.parentIsArray ? kNullInk : kPaper));
                const double valueX = keyX + measure(shownKey, 13.0) + 12.0;

                // The row's buttons, right-aligned: an x on everything that may be
                // deleted, and a + on everything that can hold more. Collected
                // apart and filed AFTER the row's own region, because the click
                // pass tests the last-filed first and a button must beat its row.
                double bx = rowRight - 4.0;
                const bool showActions = (hovered || editingThis) && !row.locked;
                std::vector<Hit> buttons;
                // Update the row button.
                // Callback time O(bytes + pixels), space O(bytes + pixels) (amortized).
                const auto rowButton = [&](const std::string& caption, Act act, const ChipStyle& style,
                                           double w) {
                    const Rect r{bx - w, y + 3.0, w, kTreeRow - 6.0};
                    ChipStyle small = style;
                    small.textSize = 12.0;
                    chip(canvas, r, caption, r.contains(mouse), small);
                    const Rect hitbox = clipTo(r, treeView);
                    if (hitbox.w > 0 && hitbox.h > 0) {
                        buttons.push_back({hitbox, act, static_cast<int>(i)});
                    }
                    bx -= w + 4.0;
                };

                Hit rowRegion{clipTo(rowRect, treeView), Act::None, static_cast<int>(i)};
                if (editingThis) {
                    rowButton("Save", Act::SaveEdit, kGoChip, 52.0);
                    const Rect field{valueX, y + 2.0, std::max(80.0, bx - 4.0 - valueX),
                                     kTreeRow - 4.0};
                    inputField(canvas, field, s.editText, "", s.editField.focused, now, &s.editField);
                    trackTextMouse(ctx.window, s.editField, field,
                                   inputFieldRun(field, s.editText, s.editField), s.editText, now);
                } else {
                    const bool armed = isArmed(s, "rm:" + pathKey(row.path), now);
                    if ((showActions || armed) && !row.fixed) {
                        rowButton(armed ? "Delete?" : "x", Act::Remove, kDangerChip,
                                  armed ? 64.0 : 22.0);
                    }
                    if (showActions && container && !node.unloaded) {
                        rowButton("+", Act::Add, kGoChip, 22.0);
                        if (textable(node)) rowButton("Text", Act::OpenText, kChip, 40.0);
                    }
                    const double valueMax = std::max(20.0, bx - 6.0 - valueX);
                    const std::string shown = ellipsize(valueText(node), 13.0, valueMax);
                    text(canvas, shown, valueX, cy, label(13.0, container ? kNullInk : valueInk(node)));
                    const std::string when = timestampHint(row.key, node);
                    const double whenX = valueX + measure(shown, 13.0) + 10.0;
                    if (!when.empty() && whenX + measure(when, 12.0) < bx - 6.0) {
                        text(canvas, when, whenX, cy, label(12.0, kNullInk));
                    }
                    if (row.locked && hovered) {
                        text(canvas, "read only", rowRight - 6.0, cy,
                             label(11.0, kNullInk, Align::Right));
                    }
                    rowRegion.act = container ? Act::Toggle : (row.locked ? Act::None : Act::Edit);
                }
                if (rowRegion.rect.w > 0 && rowRegion.rect.h > 0) regions.push_back(rowRegion);
                regions.insert(regions.end(), buttons.begin(), buttons.end());
            }
            canvas.restore();
            scrollbar(canvas, Rect{treeView.x, treeView.y + 4.0, treeView.w - 2.0, treeView.h - 13.0},
                      s.tree.contentHeight, s.tree.offset, kAdminDbSkin.accent, kScrollbarWidth);
        }
    }

    // -- the footer: how the last request went -------------------------------

    {
        const double fy = footerTop + kFooterHeight * 0.5 - 3.0;
        const std::string hint =
            !s.texting ? std::string("Enter saves, Esc cancels")
                       : "Ln " + std::to_string(s.textEditor.caretLine()) + ", Col " +
                             std::to_string(s.textEditor.caretColumn()) +
                             (s.textEditor.focused() ? "   Ctrl+S saves, Ctrl+Z undoes" : "");
        const double hintW = measure(hint, 12.0);
        text(canvas, hint, panel.right() - kPad, fy, label(12.0, kPaper, Align::Right));
        if (!s.status.empty()) {
            text(canvas, ellipsize(s.status, 13.0, panel.w - kPad * 3 - hintW), panel.x + kPad, fy,
                 label(13.0, s.statusOk ? kOkInk : kBadInk));
        }
    }

    // -- keyboard ------------------------------------------------------------

    if (s.accountsTab) {
        trackTextMouse(ctx.window, s.searchField, searchRect,
                       inputFieldRun(searchRect, s.search, s.searchField), s.search, now);
    }
    if (s.passwording && passwordRect.w > 0) {
        trackTextMouse(ctx.window, s.passwordField, passwordRect,
                       inputFieldRun(passwordRect, s.password, s.passwordField), s.password, now);
    }

    const bool enter = ctx.window.keyPressed(Key::Enter);
    const bool escape = ctx.window.keyPressed(Key::Escape);
    TextEditOptions typing;
    typing.maxBytes = 4000;

    if (s.searchField.focused) {
        ctx.wantsText = true;
        TextEditOptions search;
        // Room for a few counts at once: loadout:mythic:rose petals>=5000 ...
        search.maxBytes = 160;
        if (editText(ctx.window, s.search, s.searchField, now, search)) s.searchChangedAt = now;
        if (enter) {
            s.searchChangedAt = -1;
            net.adminDbList(s.search, 0);
            s.list.offset = 0;
        }
        if (escape) s.searchField.blur();
    }
    if (s.editing && s.editField.focused) {
        ctx.wantsText = true;
        editText(ctx.window, s.editText, s.editField, now, typing);
        if (enter) commitEdit(s, net);
    }
    if (s.editing && escape) cancelEdits(s);
    if (s.adding && (s.addKeyField.focused || s.addValueField.focused)) {
        ctx.wantsText = true;
        if (s.addKeyField.focused) {
            TextEditOptions keyTyping;
            keyTyping.maxBytes = 200;
            editText(ctx.window, s.addKey, s.addKeyField, now, keyTyping);
            if (ctx.window.keyPressed(Key::Tab)) {
                s.addKeyField.blur();
                s.addValueField.focusAtEnd(s.addValue, now);
            }
        } else {
            editText(ctx.window, s.addValue, s.addValueField, now, typing);
        }
        if (enter) commitAdd(s, net);
    }
    if (s.adding && escape) cancelEdits(s);
    if (s.passwording && s.passwordField.focused) {
        ctx.wantsText = true;
        TextEditOptions secret;
        secret.maxBytes = 128;
        secret.copyable = false;
        editText(ctx.window, s.password, s.passwordField, now, secret);
        if (enter && !s.password.empty()) {
            net.adminDbSetPassword(db.key, s.password);
            s.password.clear();
            s.passwording = false;
            s.passwordField.blur();
        }
        if (escape) {
            s.passwording = false;
            s.passwordField.blur();
        }
    }
    if (escape) s.armed.clear();

    // -- clicks --------------------------------------------------------------

    if (!ctx.released()) return true;
    for (auto it = regions.rbegin(); it != regions.rend(); ++it) {
        const Hit& region = *it;
        if (!region.rect.contains(mouse)) continue;
        const TreeRow* row = region.index >= 0 && static_cast<std::size_t>(region.index) < rows.size()
                                 ? &rows[static_cast<std::size_t>(region.index)]
                                 : nullptr;
        switch (region.act) {
            case Act::None:
                break;
            case Act::Close:
                return false;
            case Act::TabAccounts:
                if (!s.accountsTab) {
                    s.accountsTab = true;
                    s.list.offset = 0;
                }
                break;
            case Act::TabTables:
                if (s.accountsTab) {
                    s.accountsTab = false;
                    s.list.offset = 0;
                    s.searchField.blur();
                    net.adminDbTables();
                }
                break;
            case Act::PickAccount:
                if (region.index < static_cast<int>(db.accounts.size())) {
                    net.adminDbOpen(net::AdminDbScope::Account,
                                    db.accounts[static_cast<std::size_t>(region.index)].username);
                }
                break;
            case Act::PickTable:
                if (region.index < static_cast<int>(db.tables.size())) {
                    net.adminDbOpen(net::AdminDbScope::Table,
                                    db.tables[static_cast<std::size_t>(region.index)].name);
                }
                break;
            case Act::LoadMore:
                if (!db.listPending) {
                    net.adminDbList(db.listSearch, static_cast<std::uint32_t>(db.accounts.size()));
                }
                break;
            case Act::Toggle:
                if (row != nullptr) {
                    const std::string key = pathKey(row->path);
                    if (s.expanded.erase(key) == 0) {
                        s.expanded.insert(key);
                        // A container the server sent shut is asked for the
                        // first time it is opened.
                        const bool asked = std::find(db.fetching.begin(), db.fetching.end(),
                                                     row->path) != db.fetching.end();
                        if (row->node->unloaded && !asked) net.adminDbFetch(row->path);
                    }
                }
                break;
            case Act::Edit:
                if (row != nullptr) startEdit(s, *row, now);
                break;
            case Act::Add:
                if (row != nullptr) {
                    startAdd(s, row->path, row->node->type == Json::Type::Array, now);
                }
                break;
            case Act::AddEntry:
                startAdd(s, {}, region.index == 1, now);
                break;
            case Act::Remove:
                if (row != nullptr && confirmArmed(s, "rm:" + pathKey(row->path), now)) {
                    net.adminDbRemove(row->path);
                }
                break;
            case Act::SaveEdit:
                commitEdit(s, net);
                break;
            case Act::SaveAdd:
                commitAdd(s, net);
                break;
            case Act::Password:
                cancelEdits(s);
                s.textEditor.blur();
                s.passwording = !s.passwording;
                s.password.clear();
                if (s.passwording)
                    s.passwordField.focusAtEnd(s.password, now);
                else
                    s.passwordField.blur();
                break;
            case Act::SavePassword:
                if (s.password.empty()) {
                    setStatus(s, "Type the new password first.", false);
                } else {
                    net.adminDbSetPassword(db.key, s.password);
                    s.password.clear();
                    s.passwording = false;
                    s.passwordField.blur();
                }
                break;
            case Act::CancelPassword:
                s.password.clear();
                s.passwording = false;
                s.passwordField.blur();
                break;
            case Act::SignOut:
                if (confirmArmed(s, "account-signout", now)) net.adminDbSignOut(db.key);
                break;
            case Act::OpenText:
                if (row != nullptr) openText(s, db, row->path, now);
                break;
            case Act::DocText:
                openText(s, db, {"progress"}, now);
                break;
            case Act::SaveText:
                saveText(s, db, net);
                break;
            case Act::RevertText:
                if (confirmArmed(s, "text-revert", now)) {
                    reloadText(s, db);
                    setStatus(s, "Back to what the database holds.", true);
                }
                break;
            case Act::CloseText:
                if (!s.textEditor.dirty() || confirmArmed(s, "text-close", now)) closeText(s);
                break;
        }
        break;
    }
    return true;
}

} // namespace flix
