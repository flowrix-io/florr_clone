// The notifications overlay: server notices, rare crafts and redeemed codes.
//
// A fixed 600x500 card under the top icon row in the notifications blue
// (kNotificationsSkin). Top to bottom:
//
//   - the heading, an "N new" badge beside it, Mark All Read and the close
//     button in the corner;
//   - an All / Unread tab row, and at its right end a button for each tier
//     whose crafts are listed: Super, Eternal, Apex and Universal;
//   - the feed: one inset row per notice, grouped under Today / Yesterday /
//     This Week / Earlier. A row carries an icon of what it is about -- the
//     petal a craft made, on its item tile; the mob a universal spawn placed,
//     on a universal plate; a gold star for a star code, a bell otherwise --
//     a title, how long ago it arrived, the message, and a dot while unread.
//
// The feed comes from NetClient, which asks for it a page at a time over a
// socket opcode. What the panel owns is only whether THIS opening has already
// asked for its first page, which tab is showing, and the scrollbar drag --
// the entries, the in-flight flag and whether an older page exists all live
// on the connection.
//
// Read marks are kept in the settings file (ClientSettings::readNotifications),
// and this panel is their only writer.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <ctime>
#include <set>
#include <string>
#include <utility>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "client/render/sprites.h"
#include "client/ui/item_tile.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menu_widgets.h"
#include "client/ui/menus.h"
#include "client/ui/petal_hover.h"
#include "client/ui/text.h"

namespace flix {

using namespace flix::ui;

namespace {

const PanelSkin& kSkin = kNotificationsSkin;

// --- header ----------------------------------------------------------------

constexpr double kBadgeHeight = 22.0;
constexpr double kMarkAllWidth = 112.0;
constexpr double kMarkAllHeight = 25.0;
/// The header pills stand this far left of the close button, which is where
/// closeButtonHit's finger-sized corner stops.
constexpr double kCloseClearance = 17.0;
constexpr double kTabTop = 56.0;
constexpr double kTabWidth = 104.0;
constexpr double kTabHeight = 28.0;
constexpr double kTabGap = 6.0;
constexpr double kTierWidth = 72.0;

// --- feed ------------------------------------------------------------------

/// Where the scrolling feed starts, from the card's top edge, and how far it
/// is kept in from the frame on every side.
constexpr double kFeedTop = 94.0;
constexpr double kFeedInset = 10.0;
constexpr double kScrollbarWidth = 10.0;
/// ui::scrollbar's track stops this short of the bottom of its viewport.
constexpr double kTrackBottomInset = 5.0;
constexpr double kScrollbarGap = 6.0;
constexpr double kWheelStep = 100.0;
/// How close to the end a scroll has to come before the next page is asked for.
constexpr double kPagePrefetch = 100.0;

constexpr double kGroupHeight = 26.0;
constexpr double kRowGap = 8.0;
constexpr double kRowPad = 10.0;
constexpr double kRowRadius = kMenuRadius;
/// The icon's square: an item tile or a mob's plate fills it, and a round
/// icon (a star code, a plain notice) is a disc a little inside it.
constexpr double kIconSize = 40.0;
constexpr double kIconRadius = 18.0;
constexpr double kIconLeft = 12.0;
/// The message column starts here, measured from the row's left edge.
constexpr double kTextLeft = kIconLeft + kIconSize + 12.0;
constexpr double kTextRight = 14.0;
constexpr double kTitleSize = 14.0;
constexpr double kTitleLine = 20.0;
constexpr double kMessageSize = 13.0;
constexpr double kLinePitch = 17.0;
constexpr double kStampSize = 12.0;
constexpr double kUnreadDot = 4.0;
constexpr double kFooterHeight = 34.0;

/// Gold, as the shop's currency star is: a star code's icon, and the star in
/// its message.
constexpr std::uint32_t kStarGold = 0xFFD700u;
constexpr double kPi = 3.14159265358979323846;

/// What is genuinely the panel's own between frames.
///
/// The entries are not here: they belong to the connection, and a second copy
/// would be a second thing to keep true. `read` is a mirror of the settings
/// file's list, kept as a set so a row's read test is a lookup rather than a
/// scan of the whole history once per row per frame.
struct FeedState {
    bool requested = false;
    /// The Unread tab rather than All.
    bool unreadOnly = false;
    std::set<std::string> read;
    /// How many ids the mirror was built from. This panel is the only writer
    /// of that list, so a change in its length is the only way it can differ.
    std::size_t mirrored = 0;

    /// The badge's answer, and the two things it was computed from. The strip
    /// asks for it every frame and the feed changes a handful of times a
    /// session, so the count is cached against the pair.
    int unread = 0;
    std::uint32_t countedRevision = 0;
    std::size_t countedMarks = 0;
    int countedTiers = 0;
    /// Whether `unread` has ever been computed. Revision 0 is a real value, so
    /// the cache cannot key on it alone.
    bool counted = false;
};

// Feed the state.
// Time O(1), space O(1).
FeedState& feedState() {
    static FeedState state;
    return state;
}

/// The read-mark lookup set, brought up to date with the settings file's list.
/// Read the marks.
/// Time O(strings + bytes * log strings), space O(1).
const std::set<std::string>& readMarks(const std::vector<std::string>& readIds) {
    FeedState& state = feedState();
    if (state.mirrored != readIds.size()) {
        state.read.clear();
        state.read.insert(readIds.begin(), readIds.end());
        state.mirrored = readIds.size();
    }
    return state.read;
}

/// Thumb-drag state for the scrollbar: it lives between one press and the
/// release that ends it.
struct ThumbDrag {
    bool active = false;
    double startY = 0;
    double startOffset = 0;
};

// Get the thumb drag.
// Time O(1), space O(1).
ThumbDrag& thumbDrag() {
    static ThumbDrag drag;
    return drag;
}

// --- what a notice is about ----------------------------------------------------

// Get the kind color.
// Time O(1), space O(1).
std::uint32_t kindColor(net::NotificationKind kind) {
    switch (kind) {
        case net::NotificationKind::SuperCraft:
            return rarityColor(Rarity::Super);
        case net::NotificationKind::EternalCraft:
            return rarityColor(Rarity::Eternal);
        case net::NotificationKind::ApexCraft:
            return rarityColor(Rarity::Apex);
        case net::NotificationKind::UniversalCraft:
        case net::NotificationKind::UniversalSpawn:
            return rarityColor(Rarity::Universal);
        case net::NotificationKind::StarCode:
            return kStarGold;
        case net::NotificationKind::Generic:
            break;
    }
    // A plain notice is a white disc with the bell in the card's own blue.
    return kPaper;
}

// Format the kind title.
// Time O(1), space O(1).
const char* kindTitle(net::NotificationKind kind) {
    switch (kind) {
        case net::NotificationKind::SuperCraft:
            return "Super Crafted";
        case net::NotificationKind::EternalCraft:
            return "Eternal Crafted";
        case net::NotificationKind::ApexCraft:
            return "Apex Crafted";
        case net::NotificationKind::UniversalCraft:
            return "Universal Forged";
        case net::NotificationKind::UniversalSpawn:
            return "Universal Spawned";
        case net::NotificationKind::StarCode:
            return "Star Code";
        case net::NotificationKind::Generic:
            break;
    }
    return "";
}

/// A bell, drawn rather than typed: the shipped face has no glyph for one.
/// `s` is about half its height.
/// Fill the bell.
/// Time O(1), space O(1).
void fillBell(Canvas& canvas, Vec2 c, double s, std::uint32_t rgb) {
    // Convert the coordinate to a float.
    // Callback time O(1), space O(1).
    const auto f = [](double v) { return static_cast<float>(v); };
    setFill(canvas, rgb);
    canvas.beginPath();
    canvas.moveTo(f(c.x - s * 0.95), f(c.y + s * 0.55));
    canvas.lineTo(f(c.x - s * 0.7), f(c.y + s * 0.3));
    canvas.lineTo(f(c.x - s * 0.7), f(c.y - s * 0.2));
    canvas.arc(f(c.x), f(c.y - s * 0.2), f(s * 0.7), static_cast<float>(kPi), 0.0f);
    canvas.lineTo(f(c.x + s * 0.7), f(c.y + s * 0.3));
    canvas.lineTo(f(c.x + s * 0.95), f(c.y + s * 0.55));
    canvas.closePath();
    canvas.fill();
    canvas.beginPath();
    canvas.arc(f(c.x), f(c.y + s * 0.78), f(s * 0.24), 0.0f, static_cast<float>(kPi * 2.0));
    canvas.fill();
}

/// A cut gem, for a craft: a diamond with a flat top.
/// Fill the gem.
/// Time O(1), space O(1).
void fillGem(Canvas& canvas, Vec2 c, double s, std::uint32_t rgb) {
    // Convert the coordinate to a float.
    // Callback time O(1), space O(1).
    const auto f = [](double v) { return static_cast<float>(v); };
    setFill(canvas, rgb);
    canvas.beginPath();
    canvas.moveTo(f(c.x - s * 0.5), f(c.y - s * 0.6));
    canvas.lineTo(f(c.x + s * 0.5), f(c.y - s * 0.6));
    canvas.lineTo(f(c.x + s * 0.9), f(c.y - s * 0.15));
    canvas.lineTo(f(c.x), f(c.y + s * 0.8));
    canvas.lineTo(f(c.x - s * 0.9), f(c.y - s * 0.15));
    canvas.closePath();
    canvas.fill();
}

/// The tier a craft notice's petal was made at, or a universal spawn's mob
/// stands at.
/// Get the subject rarity.
/// Time O(1), space O(1).
Rarity subjectRarity(net::NotificationKind kind) {
    switch (kind) {
        case net::NotificationKind::SuperCraft:
            return Rarity::Super;
        case net::NotificationKind::EternalCraft:
            return Rarity::Eternal;
        case net::NotificationKind::ApexCraft:
            return Rarity::Apex;
        default:
            return Rarity::Universal;
    }
}

// Check for a craft.
// Time O(1), space O(1).
bool isCraft(net::NotificationKind kind) {
    return kind == net::NotificationKind::SuperCraft || kind == net::NotificationKind::EternalCraft ||
           kind == net::NotificationKind::ApexCraft || kind == net::NotificationKind::UniversalCraft;
}

/// The tiers a craft notice can be filtered by, in ClientSettings::craftNotices'
/// bit order.
struct CraftTier {
    net::NotificationKind kind;
    const char* label;
};
constexpr CraftTier kCraftTiers[] = {
    {net::NotificationKind::SuperCraft, "Super"},
    {net::NotificationKind::EternalCraft, "Eternal"},
    {net::NotificationKind::ApexCraft, "Apex"},
    {net::NotificationKind::UniversalCraft, "Universal"},
};
constexpr int kCraftTierCount = static_cast<int>(sizeof(kCraftTiers) / sizeof(kCraftTiers[0]));

/// Whether the player's choice of tiers leaves this notice in.
/// Check the notice listed.
/// Time O(1), space O(1).
bool noticeListed(int craftNotices, net::NotificationKind kind) {
    for (int i = 0; i < kCraftTierCount; ++i) {
        if (kCraftTiers[i].kind == kind) return (craftNotices >> i & 1) != 0;
    }
    return true;
}

// Render the kind icon.
// Time O(1), space O(1).
void drawKindIcon(Canvas& canvas, Vec2 centre, double radius, net::NotificationKind kind) {
    const std::uint32_t color = kindColor(kind);
    disc(canvas, centre, radius, color, borderOf(color), 3.0);
    // White on the disc unless the disc is itself near white (a notice, an
    // eternal), where the glyph takes the disc's own border shade instead.
    const double luma =
        0.299 * ((color >> 16) & 0xFF) + 0.587 * ((color >> 8) & 0xFF) + 0.114 * (color & 0xFF);
    const std::uint32_t ink = kind == net::NotificationKind::Generic ? kSkin.fill
                              : luma > 200.0                         ? borderOf(color)
                                                                     : kPaper;
    const double glyph = radius * 0.62;
    switch (kind) {
        case net::NotificationKind::StarCode:
            fillStar(canvas, centre, glyph, ink);
            break;
        case net::NotificationKind::Generic:
            fillBell(canvas, centre, glyph, ink);
            break;
        default:
            fillGem(canvas, centre, glyph, ink);
            break;
    }
}

/// A row's icon in the square `box`: the crafted petal on its item tile, the
/// spawned mob on a universal plate drawn as the Mob Gallery draws it, and
/// otherwise -- or when this build has no such petal or mob -- the round
/// icon of the notice's kind.
/// Render the notice icon.
/// Time O(T), space O(S) (including drawItemTile() and drawGalleryMob()).
void drawNoticeIcon(MenuContext& ctx, Rect box, const NotificationEntry& notice) {
    Canvas& canvas = ctx.canvas;
    const ContentRegistry& registry = content();
    if (isCraft(notice.kind) && notice.subject < registry.petalCount()) {
        ItemTile tile;
        tile.petalIndex = notice.subject;
        tile.rarity = subjectRarity(notice.kind);
        tile.timeSeconds = ctx.timeSeconds;
        drawItemTile(canvas, ctx.sprites, box, tile);
        return;
    }
    if (notice.kind == net::NotificationKind::UniversalSpawn && notice.subject < registry.mobCount()) {
        const Rarity rarity = subjectRarity(notice.kind);
        // The gallery's 60-unit cell, scaled down to the icon: its rim, its
        // corner and its picture of the mob, all in proportion.
        const double scale = box.w / kCellSize;
        // Convert the coordinate to a float.
        // Callback time O(1), space O(1).
        const auto f = [](double v) { return static_cast<float>(v); };
        canvas.save();
        canvas.beginPath();
        canvas.roundRect(f(box.x), f(box.y), f(box.w), f(box.h), f(5.0 * scale));
        setFill(canvas, rarityColor(rarity));
        canvas.fill();
        canvas.clip();
        canvas.translate(f(box.x), f(box.y));
        canvas.scale(f(scale), f(scale));
        drawGalleryMob(canvas, registry, ctx.sprites, ctx.renderer, notice.subject, rarity,
                       Rect{0.0, 0.0, kCellSize, kCellSize}, ctx.timeSeconds);
        canvas.restore();
        canvas.beginPath();
        canvas.roundRect(f(box.x), f(box.y), f(box.w), f(box.h), f(5.0 * scale));
        setStroke(canvas, shade(rarityColor(rarity), kItemTilePlateShade));
        canvas.setLineWidth(f(4.0 * scale));
        canvas.stroke();
        return;
    }
    drawKindIcon(canvas, Vec2{box.x + box.w * 0.5, box.y + box.h * 0.5}, kIconRadius, notice.kind);
}

// --- the star in a star code's message ---------------------------------------

/// The star a redeemed star code's notice is written with, U+2B50. The shipped
/// face has no glyph for it, so -- as in the shop -- the star is a PATH,
/// measured and painted in the run of text where it sits.
const char kStar[] = "\xE2\xAD\x90";
constexpr std::size_t kStarBytes = sizeof kStar - 1;
/// The star's advance and its diameter, both in multiples of the type size.
constexpr double kStarAdvance = 1.15;
constexpr double kStarDiameter = 1.0;

/// Calls `run` for each stretch of ordinary text in `s`, and `star` for each
/// star between them, so measuring and painting walk the string the same way.
/// Visit each message piece.
/// Time O(items * bytes), space O(bytes).
template <typename RunFn, typename StarFn>
void forEachMessagePiece(const std::string& s, RunFn run, StarFn star) {
    std::size_t at = 0;
    for (;;) {
        const std::size_t hit = s.find(kStar, at);
        run(s.substr(at, hit == std::string::npos ? std::string::npos : hit - at));
        if (hit == std::string::npos) return;
        star();
        at = hit + kStarBytes;
    }
}

// Measure the message.
// Time O(items * bytes), space O(bytes).
double measureMessage(const std::string& s, double size) {
    if (s.find(kStar) == std::string::npos) return measure(s, size);
    double width = 0;
    forEachMessagePiece(
        // Measure the text run.
        // Callback time O(bytes), space O(bytes).
        s, [&](const std::string& run) { width += measure(run, size); },
        // Include the width of the star.
        // Callback time O(1), space O(1).
        [&] { width += size * kStarAdvance; });
    return width;
}

/// text(), with the star drawn where the face has nothing to type. Left
/// aligned, middle baseline: `y` is the line's centre.
/// Format the message text.
/// Time O(pixels + items * bytes), space O(bytes + pixels).
void messageText(Canvas& canvas, const std::string& s, double x, double y, const TextStyle& style) {
    if (s.find(kStar) == std::string::npos) {
        text(canvas, s, x, y, style);
        return;
    }
    const double baseline = y + (ascent(style.size) + descent(style.size)) * 0.5;
    double pen = x;
    forEachMessagePiece(
        s,
        // Render the text and advance the cursor.
        // Callback time O(bytes + pixels), space O(bytes + pixels).
        [&](const std::string& run) {
            paintRun(canvas, run, pen, baseline, style);
            pen += measure(run, style.size);
        },
        // Draw the star in the message.
        // Callback time O(1), space O(1).
        [&] {
            const double advance = style.size * kStarAdvance;
            fillStar(canvas, {pen + advance * 0.5, y}, style.size * kStarDiameter * 0.5, kStarGold);
            pen += advance;
        });
}

// --- wrapping ----------------------------------------------------------------

/// Greedy word wrap. Hard newlines always break; a single word wider than the
/// line is left to overflow rather than being cut mid-word.
/// Wrap the message.
/// Time O(n^3 + T), space O(bytes + items^2 + S) (including measureMessage()).
std::vector<std::string> wrapMessage(const std::string& message, double maxWidth) {
    std::vector<std::string> lines;
    std::size_t at = 0;
    for (;;) {
        const std::size_t end = message.find('\n', at);
        const std::string paragraph =
            message.substr(at, end == std::string::npos ? std::string::npos : end - at);

        std::string current;
        std::size_t word = 0;
        for (;;) {
            const std::size_t space = paragraph.find(' ', word);
            const std::string piece =
                paragraph.substr(word, space == std::string::npos ? std::string::npos : space - word);
            if (!piece.empty()) {
                const std::string candidate = current.empty() ? piece : current + " " + piece;
                if (current.empty() || measureMessage(candidate, kMessageSize) <= maxWidth) {
                    current = candidate;
                } else {
                    lines.push_back(current);
                    current = piece;
                }
            }
            if (space == std::string::npos) break;
            word = space + 1;
        }
        if (!current.empty()) lines.push_back(current);

        if (end == std::string::npos) break;
        at = end + 1;
    }
    if (lines.empty()) lines.emplace_back();
    return lines;
}

// --- time ----------------------------------------------------------------------

/// "now", "5m ago", "3h ago", "2d ago", "6w ago".
/// Get the time ago.
/// Time O(bytes), space O(bytes).
std::string timeAgo(double stampMillis, double nowMillis) {
    const long long seconds = std::max(0LL, static_cast<long long>((nowMillis - stampMillis) / 1000.0));
    const long long minutes = seconds / 60;
    const long long hours = minutes / 60;
    const long long days = hours / 24;
    if (days >= 14) return std::to_string(days / 7) + "w ago";
    if (days > 0) return std::to_string(days) + "d ago";
    if (hours > 0) return std::to_string(hours) + "h ago";
    if (minutes > 0) return std::to_string(minutes) + "m ago";
    return "now";
}

enum class Day { Today, Yesterday, ThisWeek, Earlier };

// Format the day label.
// Time O(1), space O(1).
const char* dayLabel(Day day) {
    switch (day) {
        case Day::Today:
            return "Today";
        case Day::Yesterday:
            return "Yesterday";
        case Day::ThisWeek:
            return "This Week";
        case Day::Earlier:
            break;
    }
    return "Much Earlier";
}

/// The Unix millisecond of the most recent local midnight: the groups are
/// calendar days where the player is, not 24-hour windows.
/// Get the local midnight time in milliseconds.
/// Time O(1), space O(1).
double localMidnightMillis(double nowMillis) {
    std::time_t now = static_cast<std::time_t>(nowMillis / 1000.0);
    std::tm local = *std::localtime(&now);
    local.tm_hour = 0;
    local.tm_min = 0;
    local.tm_sec = 0;
    return static_cast<double>(std::mktime(&local)) * 1000.0;
}

// Get the day.
// Time O(1), space O(1).
Day dayOf(double stampMillis, double midnightMillis) {
    constexpr double kDayMillis = 86400.0 * 1000.0;
    if (stampMillis >= midnightMillis) return Day::Today;
    if (stampMillis >= midnightMillis - kDayMillis) return Day::Yesterday;
    if (stampMillis >= midnightMillis - 6.0 * kDayMillis) return Day::ThisWeek;
    return Day::Earlier;
}

// --- layout ------------------------------------------------------------------

/// One thing in the feed, positioned from the top of the content.
struct FeedItem {
    double y = 0;
    double height = 0;
    /// Null for a group heading.
    const NotificationEntry* notice = nullptr;
    Day day = Day::Today;
    std::vector<std::string> lines;
};

struct FeedLayout {
    std::vector<FeedItem> items;
    double contentHeight = 0;
};

// Lay out the feed.
// Time O(entries + T), space O(S) (including wrapMessage()).
FeedLayout layoutFeed(const std::vector<const NotificationEntry*>& shown, double rowWidth,
                      double midnight, bool footer) {
    FeedLayout layout;
    const double textWidth = rowWidth - kTextLeft - kTextRight;
    double y = 0;
    bool first = true;
    Day current = Day::Today;
    for (const NotificationEntry* notice : shown) {
        const Day day = dayOf(notice->timestampMillis, midnight);
        if (first || day != current) {
            FeedItem heading;
            heading.y = y;
            heading.height = kGroupHeight;
            heading.day = day;
            layout.items.push_back(heading);
            y += kGroupHeight;
            current = day;
            first = false;
        }
        FeedItem row;
        row.y = y;
        row.notice = notice;
        row.day = day;
        row.lines = wrapMessage(notice->message, textWidth);
        row.height =
            std::max(kRowPad * 2.0 + kIconSize,
                     kRowPad * 2.0 + kTitleLine + static_cast<double>(row.lines.size()) * kLinePitch);
        y += row.height;
        layout.items.push_back(std::move(row));
        y += kRowGap;
    }
    if (footer) y += kFooterHeight;
    layout.contentHeight = y;
    return layout;
}

} // namespace

#ifdef __EMSCRIPTEN__
// Start the timer on the first visible frame. Once displayed, a banner
// expires on the browser clock even if the game is later paused.
EM_JS_DEPS(flix_push_notice, "$stringToUTF8");
EM_JS(double, flix_push_notice, (char* body, int capacity), {
    const push = Module.webPush;
    if (!push || !push.enabled || !push.notice || document.hidden) return 0;
    const now = performance.now();
    if (!push.notice.until) push.notice.until = now + 6000;
    const left = push.notice.until - now;
    if (left <= 0) {
        push.notice = null;
        return 0;
    }
    if (push.notice.body) {
        stringToUTF8(push.notice.body, body, capacity);
        push.notice.body = null;
    }
    return left;
});

void drawPushNotice(Canvas& canvas, int viewWidth) {
    static char message[2048];
    const double left = flix_push_notice(message, sizeof message);
    if (left <= 0.0 || viewWidth < 160) return;
    const double width = std::min(380.0, viewWidth - 24.0);
    const double textWidth = width - 64.0;
    static std::vector<std::string> lines;
    static std::string previous;
    static double previousWidth = 0.0;
    if (previous != message || previousWidth != textWidth) {
        previous = message;
        previousWidth = textWidth;
        lines = wrapMessage(previous, textWidth);
        if (lines.size() > 3) {
            lines.resize(3);
            lines.back() += "...";
        }
        for (auto& line : lines) line = ellipsize(line, kMessageSize, textWidth);
    }
    const Rect card{viewWidth - width - 12.0, 12.0, width, 38.0 + lines.size() * kLinePitch};
    canvas.save();
    canvas.setGlobalAlpha(static_cast<float>(std::min(1.0, left / 300.0)));
    panelCard(canvas, card, kSkin);
    fillBell(canvas, {card.x + 26.0, card.y + card.h * 0.5}, 11.0, kPaper);
    const double x = card.x + 49.0;
    text(canvas, "Flowrix", x, card.y + 18.0, labelStyle(15.0, kPaper));
    const auto style = labelStyle(kMessageSize, kPaper);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        messageText(canvas, lines[i], x, card.y + 37.0 + i * kLinePitch, style);
    }
    canvas.restore();
}
#endif

// Get the preferred width.
// Time O(1), space O(1).
double NotificationsPanel::preferredWidth() {
    return 600.0;
}

// Reset the notifications panel.
// Time O(1), space O(1).
void NotificationsPanel::reset() {
    scroll_ = {};
    thumbDrag() = {};
    // Every opening asks again, and starts on All.
    feedState().requested = false;
    feedState().unreadOnly = false;
}

// Render the notifications panel.
// Time O(n^2 log n + T), space O(entries + bytes + S) (amortized).
bool NotificationsPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    FeedState& state = feedState();

    if (!state.requested) {
        state.requested = true;
        ctx.net.requestNotifications(kNotificationPage, 0);
    }

    const std::vector<NotificationEntry>& entries = ctx.net.notifications();
    const bool loading = ctx.net.notificationsPending();
    const bool hasMore = ctx.net.notificationsHaveMore();

    // The settings file's list is the record; this set is only a lookup over it.
    std::vector<std::string>& readIds = ctx.settings.readNotifications;
    const std::set<std::string>& read = readMarks(readIds);
    // Mark the read.
    // Callback time O(bytes * log strings), space O(1) (amortized).
    const auto markRead = [&](const std::string& id) {
        if (!state.read.insert(id).second) return;
        readIds.push_back(id);
        state.mirrored = readIds.size();
    };
    const int unread = notificationsUnread(ctx.net, ctx.settings);

    std::vector<const NotificationEntry*> shown;
    shown.reserve(entries.size());
    for (const NotificationEntry& notice : entries) {
        if (!noticeListed(ctx.settings.craftNotices, notice.kind)) continue;
        if (!state.unreadOnly || read.count(notice.id) == 0) shown.push_back(&notice);
    }

    // --- geometry ---

    const Rect closeRect = closeButtonRect(panel);
    const Rect markAllRect{closeRect.x - kCloseClearance - kMarkAllWidth,
                           closeRect.y + (closeRect.h - kMarkAllHeight) * 0.5, kMarkAllWidth,
                           kMarkAllHeight};
    const double left = panel.x + kMenuBorder + kFeedInset;
    const Rect allTab{left, panel.y + kTabTop, kTabWidth, kTabHeight};
    const Rect unreadTab{allTab.right() + kTabGap, allTab.y, kTabWidth, kTabHeight};
    const Rect view{left, panel.y + kFeedTop, panel.w - (kMenuBorder + kFeedInset) * 2.0,
                    std::max(0.0, panel.bottom() - kMenuBorder - kFeedInset - (panel.y + kFeedTop))};
    const Rect track{view.right() - kScrollbarWidth, view.y, kScrollbarWidth,
                     std::max(0.0, view.h - kTrackBottomInset)};

    const auto tierButton = [&](int i) {
        return Rect{view.right() - (kCraftTierCount - i) * (kTierWidth + kTabGap) + kTabGap, allTab.y,
                    kTierWidth, kTabHeight};
    };

    // Laid out at full width first; a feed that needs the scrollbar is laid
    // out again against the narrower column, which can only make it longer.
    const double now = static_cast<double>(wallClockMillis());
    const double midnight = localMidnightMillis(now);
    const bool footer = hasMore && !shown.empty();
    FeedLayout layout = layoutFeed(shown, view.w, midnight, footer);
    const bool scrollable = layout.contentHeight > view.h;
    if (scrollable) {
        layout = layoutFeed(shown, view.w - kScrollbarWidth - kScrollbarGap, midnight, footer);
    }
    const double rowWidth = scrollable ? view.w - kScrollbarWidth - kScrollbarGap : view.w;

    scroll_.contentHeight = layout.contentHeight;
    scroll_.viewHeight = view.h;
    const double maxScroll = scroll_.maxOffset();

    // --- scrolling ---

    const bool wheeled = ctx.wheel() != 0.0f && panel.contains(mouse);
    if (wheeled) scroll_.offset -= ctx.wheel() * kWheelStep;
    // Held for a feed that still has pages to fetch even when this one fits,
    // since dragging it is what asks for the next.
    const Rect body{view.x, view.y, rowWidth, view.h};
    const double dragged = touchScroll(ctx.window, body, scrollable || hasMore);
    scroll_.offset -= dragged;

    ThumbDrag& drag = thumbDrag();
    if (ctx.pressed() && scrollable && track.contains(mouse)) {
        drag.active = true;
        drag.startY = mouse.y;
        drag.startOffset = scroll_.offset;
    }
    if (!ctx.window.mouseDown(MouseButton::Left)) drag.active = false;
    if (drag.active && layout.contentHeight > 0) {
        const double thumb = track.h * (view.h / layout.contentHeight);
        const double travel = std::max(1.0, track.h - thumb);
        scroll_.offset = drag.startOffset + (mouse.y - drag.startY) / travel * maxScroll;
    }
    scroll_.offset = clamp(scroll_.offset, 0.0, maxScroll);

    // A page can be all crafts of tiers that are off, which leaves nothing to
    // scroll to ask for the next: asked for here, up to a point.
    constexpr std::size_t kMostFetchedUnasked = 500;
    if (!scrollable && ctx.settings.craftNotices != 0xF && hasMore && !loading && !entries.empty() &&
        entries.size() < kMostFetchedUnasked) {
        ctx.net.requestNotifications(kNotificationPage, entries.back().timestampMillis);
    } else if ((wheeled || dragged != 0.0 || drag.active) && hasMore && !loading && !entries.empty() &&
        scroll_.offset >= maxScroll - kPagePrefetch) {
        ctx.net.requestNotifications(kNotificationPage, entries.back().timestampMillis);
    }

    // --- chrome ---

    panelCard(canvas, panel, kSkin);
    panelHeading(canvas, panel, "Notifications");

    if (unread > 0) {
        const double headingRight =
            panel.x + kMenuPadding + 6.0 + measure("Notifications", 20.0) + 10.0;
        TextStyle badgeText = labelStyle(12.0, kPaper);
        badgeText.align = Align::Centre;
        const std::string label = std::to_string(unread) + " new";
        const Rect badge{headingRight, panel.y + kMenuPadding + 6.0 + 1.0, measure(label, 12.0) + 18.0,
                         kBadgeHeight};
        fillRound(canvas, badge, kBadgeHeight * 0.5, kSkin.border);
        text(canvas, label, badge.x + badge.w * 0.5, badge.y + badge.h * 0.5, badgeText);
    }

    // The theme's continue blue while there is something to mark, its grey
    // (kControlMid) when there is not -- as the Achievements' Claim all.
    {
        const bool canMark = unread > 0;
        ButtonStyle style;
        style.fill = canMark ? kContinue : kControlMid;
        style.outlineWidth = 3.0;
        style.textSize = 13.0;
        button(canvas, markAllRect, "Mark All Read", canMark && markAllRect.contains(mouse), false,
               style);
    }
    panelClose(canvas, closeRect, closeRect.contains(mouse));

    // The showing tab is the "on" green (kAccent); the other is the regular
    // blue button (kContinue) it switches to.
    // Build the tab.
    // Callback time O(bytes + pixels), space O(bytes + pixels).
    const auto tab = [&](Rect r, const std::string& label, bool active) {
        ButtonStyle style;
        style.fill = active ? kAccent : kContinue;
        style.outlineWidth = 3.0;
        style.textSize = 14.0;
        button(canvas, r, label, !active && r.contains(mouse), false, style);
    };
    tab(allTab, "All", !state.unreadOnly);
    tab(unreadTab, unread > 0 ? "Unread (" + std::to_string(unread) + ")" : "Unread", state.unreadOnly);

    // In its tier's colour while its crafts are listed, grey while they are not.
    TextStyle tierLabel = labelStyle(13.0, kPaper);
    tierLabel.align = Align::Right;
    text(canvas, "Crafts", tierButton(0).x - 8.0, allTab.y + allTab.h * 0.5, tierLabel);
    for (int i = 0; i < kCraftTierCount; ++i) {
        const Rect r = tierButton(i);
        ButtonStyle style;
        style.fill = (ctx.settings.craftNotices >> i & 1) != 0 ? kindColor(kCraftTiers[i].kind)
                                                               : kControlMid;
        style.outlineWidth = 3.0;
        style.textSize = 13.0;
        button(canvas, r, kCraftTiers[i].label, r.contains(mouse), false, style);
    }

    // --- feed ---

    canvas.save();
    roundPath(canvas, view, kRowRadius);
    canvas.clip();
    // A petal tile scrolled half out of the feed answers the pointer only for
    // the half that is drawn. Lives to the end of the frame's render, past
    // the restore below, which draws no tiles.
    const PetalHoverClip hoverClip(canvas, Rect{view.x, view.y, rowWidth, view.h});

    const double top = view.y - scroll_.offset;
    const bool pointerInFeed = view.contains(mouse) && mouse.x < view.x + rowWidth;
    const NotificationEntry* hovered = nullptr;

    if (shown.empty()) {
        const Vec2 centre{view.x + view.w * 0.5, view.y + view.h * 0.4};
        if (loading) {
            TextStyle wait = labelStyle(15.0, kPaper);
            wait.align = Align::Centre;
            text(canvas, "Loading...", centre.x, centre.y, wait);
        } else {
            disc(canvas, centre, 34.0, kSkin.border, borderOf(kSkin.border), 4.0);
            fillBell(canvas, centre, 20.0, kPaper);
            TextStyle headline = labelStyle(17.0, kPaper);
            headline.align = Align::Centre;
            const bool caughtUp = state.unreadOnly && !entries.empty();
            const bool allOff = !caughtUp && !entries.empty();
            text(canvas,
                 caughtUp ? "You're all caught up"
                 : allOff ? "Nothing to show"
                          : "No notifications yet",
                 centre.x,
                 centre.y + 58.0, headline);
            TextStyle caption = labelStyle(13.0, kPaper);
            caption.align = Align::Centre;
            textAtAlpha(canvas,
                        caughtUp ? "Everything here has been read."
                        : allOff ? "Turn a rarity on above to see its crafts."
                                 : "Rare crafts, star codes and server news land here.",
                        centre.x, centre.y + 82.0, caption, 0.8);
        }
    }

    for (const FeedItem& item : layout.items) {
        const Rect box{view.x, top + item.y, rowWidth, item.height};
        if (box.bottom() < view.y || box.y > view.bottom()) continue;

        if (item.notice == nullptr) {
            // A group heading: the day, and a rule running out to the edge.
            TextStyle label = labelStyle(13.0, kPaper);
            const double mid = box.y + kGroupHeight * 0.5;
            text(canvas, dayLabel(item.day), box.x + 2.0, mid, label);
            const double ruleX = box.x + 2.0 + measure(dayLabel(item.day), 13.0) + 10.0;
            if (ruleX < box.right()) {
                fillRound(canvas, Rect{ruleX, mid - 1.5, box.right() - ruleX, 3.0}, 1.5, kSkin.accent);
            }
            continue;
        }

        const NotificationEntry& notice = *item.notice;
        const bool isRead = read.count(notice.id) != 0;
        // Only an unread row answers the pointer: clicking one is what marks
        // it read, and a read row has nothing left to do.
        const bool over = pointerInFeed && !isRead && box.contains(mouse);
        if (over) hovered = item.notice;

        // Unread rows sit solid in the border shade; read ones fade back into
        // the card. The pointer draws a light ring just inside the row, as the
        // Mob Gallery marks the cell under it, rather than changing the fill:
        // a lighter row is what a READ one looks like.
        fillRound(canvas, box, kRowRadius, kSkin.border, isRead ? 0.3 : 1.0);
        if (over) {
            setStroke(canvas, kPaper, 0.7);
            canvas.setLineWidth(2.0f);
            roundPath(canvas, Rect{box.x + 1.0, box.y + 1.0, box.w - 2.0, box.h - 2.0},
                      kRowRadius - 1.0);
            canvas.stroke();
        }

        drawNoticeIcon(ctx, Rect{box.x + kIconLeft, box.y + kRowPad, kIconSize, kIconSize}, notice);

        const double textX = box.x + kTextLeft;
        const double titleY = box.y + kRowPad + kTitleLine * 0.5;
        text(canvas, kindTitle(notice.kind), textX, titleY, labelStyle(kTitleSize, kPaper));

        TextStyle stamp = labelStyle(kStampSize, kPaper);
        stamp.align = Align::Right;
        const std::string ago = timeAgo(notice.timestampMillis, now);
        const double stampRight = box.right() - kTextRight;
        textAtAlpha(canvas, ago, stampRight, titleY, stamp, 0.8);
        if (!isRead) {
            disc(canvas, Vec2{stampRight - measure(ago, kStampSize) - 8.0 - kUnreadDot, titleY},
                 kUnreadDot, kWarning, borderOf(kWarning), 1.5);
        }

        const TextStyle body = labelStyle(kMessageSize, kPaper);
        double lineY = box.y + kRowPad + kTitleLine + kLinePitch * 0.5;
        // A read message steps back a little, so the unread ones lead.
        if (isRead) canvas.setGlobalAlpha(0.8f);
        for (const std::string& line : item.lines) {
            if (!line.empty()) messageText(canvas, line, textX, lineY, body);
            lineY += kLinePitch;
        }
        if (isRead) canvas.setGlobalAlpha(1.0f);
    }

    if (footer) {
        TextStyle more = labelStyle(13.0, kPaper);
        more.align = Align::Centre;
        textAtAlpha(canvas, loading ? "Loading..." : "Scroll for more", view.x + rowWidth * 0.5,
                    top + layout.contentHeight - kFooterHeight * 0.5, more, 0.8);
    }
    canvas.restore();

    scrollbar(canvas, track, layout.contentHeight, scroll_.offset, kSkin.accent, kScrollbarWidth);

    // --- clicks ---

    if (!ctx.released()) return true;
    if (closeButtonHit(panel, ctx.window).contains(mouse)) return false;
    if (markAllRect.contains(mouse)) {
        // Every LOADED id: a page never fetched was never shown as unread.
        for (const NotificationEntry& notice : entries)
            markRead(notice.id);
        return true;
    }
    for (int i = 0; i < kCraftTierCount; ++i) {
        if (!tierButton(i).contains(mouse)) continue;
        ctx.settings.craftNotices ^= 1 << i;
        scroll_.offset = 0;
        drag.active = false;
        return true;
    }
    if (allTab.contains(mouse) || unreadTab.contains(mouse)) {
        const bool unreadOnly = unreadTab.contains(mouse);
        if (unreadOnly != state.unreadOnly) {
            state.unreadOnly = unreadOnly;
            scroll_.offset = 0;
            drag.active = false;
        }
        return true;
    }
    if (hovered != nullptr) markRead(hovered->id);
    return true;
}

// Get the notifications unread.
// Time O(n^2 log n), space O(1).
int notificationsUnread(const NetClient& net, const ClientSettings& settings) {
    FeedState& state = feedState();
    const std::set<std::string>& read = readMarks(settings.readNotifications);
    // Every part of the answer: a page landing changes the entries, reading a
    // row the marks, and a tier button what is listed. Nothing else can move
    // the count.
    if (state.counted && state.countedRevision == net.notificationsRevision() &&
        state.countedMarks == read.size() && state.countedTiers == settings.craftNotices) {
        return state.unread;
    }
    state.counted = true;
    state.countedRevision = net.notificationsRevision();
    state.countedMarks = read.size();
    state.countedTiers = settings.craftNotices;
    state.unread = 0;
    for (const NotificationEntry& notice : net.notifications()) {
        if (noticeListed(settings.craftNotices, notice.kind) && read.count(notice.id) == 0)
            ++state.unread;
    }
    return state.unread;
}

} // namespace flix
