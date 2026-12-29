// The friends overlay: the player's friends, whoever is asking to be one, and
// the block list.
//
// The guild card again (menu_guild.cpp), in its own pink: a title, a band of
// rows running edge to edge and a footer. A row is a flower in a box, the name in the
// colours that player wears, and its buttons, always up rather than only under
// the pointer: they are what the list is for. The footer turns the card to the
// requests waiting on the player and to the block list, which are laid out the
// same with their own buttons, holds the field a player is added by, and asks
// before a friend is removed or blocked.
//
// Everything here comes from NetClient::friends(), which the server sends
// whole whenever any of it changes, and everything the card does is sent as
// the chat command that does it (server/friends.cpp), so the menu and /friend
// cannot come to disagree.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "client/render/world_renderer.h"
#include "client/ui/menu_style.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menu_widgets.h"
#include "client/ui/menus.h"
#include "client/ui/name_style.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "client/ui/text_select.h"
#include "shared/core/text.h"

namespace flix {

using namespace flix::ui;

namespace {

// --- the card: the guild's, a little wider for the row's buttons --------------

constexpr double kPanelWidth = 600.0;
constexpr double kPanelHeight = 598.0;
constexpr double kPanelMinHeight = 340.0;

constexpr std::uint32_t kFrame = kFriendsSkin.border;
constexpr std::uint32_t kThumb = kFriendsSkin.accent;
/// The rim of a neutral button on the band, where the band's own colour would
/// vanish.
constexpr std::uint32_t kDeep = borderOf(kFriendsSkin.accent);

constexpr double kTitleSize = 24.0;
constexpr double kTitleBaseline = 39.0;
constexpr double kListHeadingSize = 16.0;
/// The heading's baseline under the card's top, and the band under that.
constexpr double kHeadingBaseline = 66.0;
constexpr double kBandGap = 11.0;

// --- the rows -----------------------------------------------------------------

constexpr double kRowPitch = 54.0;
constexpr double kRowLead = 8.0;
constexpr double kStarX = 27.0;
constexpr double kStarRadius = 10.0;
/// The box a flower stands in, and the flower's own radius in it.
constexpr double kFlowerBox = 42.0;
constexpr double kFlowerX = 46.0;
constexpr double kFlowerRadius = 13.0;
constexpr double kNameX = kFlowerX + kFlowerBox + 11.0;
constexpr double kNameSize = 17.0;
constexpr double kDetailSize = 13.0;
constexpr double kDotRadius = 5.0;
constexpr std::uint32_t kOnlineDot = 0x62FF74u;
constexpr std::uint32_t kOfflineDot = 0xFF6362u;
constexpr std::uint32_t kStarOn = 0xFFD700u;

constexpr double kRowButtonHeight = 26.0;
constexpr double kRowButtonTextSize = 13.0;
constexpr double kRowButtonGap = 6.0;
/// The buttons' right edge, clear of the scrollbar.
constexpr double kRowButtonRight = 32.0;

constexpr double kThumbWidth = 8.0;
constexpr double kThumbRight = 16.5;
constexpr double kThumbInset = 10.0;
constexpr double kThumbMinHeight = 32.0;
constexpr double kWheelStep = 100.0;

// --- the footer ---------------------------------------------------------------

constexpr double kFooterHeight = 48.0;
constexpr double kButtonHeight = 32.0;
constexpr double kFooterTextSize = 16.0;
constexpr double kButtonMargin = 15.0;
constexpr double kButtonGap = 8.0;
constexpr double kSubmitWidth = 74.0;

constexpr std::uint32_t kAcceptFace = 0x6CBF5Eu;
constexpr std::uint32_t kAcceptRim = borderOf(kAcceptFace);
constexpr double kMiddleNudge = 1.0;
constexpr std::size_t kUsernameLimit = 24;

enum class FriendAction : std::uint8_t {
    None,
    Close,
    Submit,
    ShowFriends,
    ShowRequests,
    ShowBlocks,
    Star,
    View,
    Whisper,
    Squad,
    Block,
    Unfriend,
    Accept,
    Decline,
    Unblock,
    Confirm,
    Cancel,
};

/// Which of the three lists the card is showing.
enum class Page : std::uint8_t { Friends, Requests, Blocks };

/// Everything the card keeps between frames beyond its scroll. At file scope
/// as the guild card's is: there is one panel.
struct Form {
    Page page = Page::Friends;
    /// Block or Unfriend while the footer is asking about `member`.
    FriendAction asking = FriendAction::None;
    std::string member;
    std::string name;
    TextFieldState nameState;
    /// Whether this opening has asked how everyone looks now.
    bool refreshed = false;
    bool dragging = false;
    double dragY = 0;
    double dragOffset = 0;
};

// Get the form.
// Time O(1), space O(1).
Form& form() {
    static Form state;
    return state;
}

struct HitRegion {
    Rect rect;
    FriendAction action = FriendAction::None;
    std::string member;
};

// Format the card text.
// Time O(1), space O(1).
TextStyle cardText(double size, Align align = Align::Left, Baseline baseline = Baseline::Middle) {
    TextStyle style;
    style.size = size;
    style.fill = kPaper;
    style.align = align;
    style.baseline = baseline;
    style.roundJoin = true;
    return style;
}

// Render the card button.
// Time O(bytes + pixels), space O(bytes + pixels).
void cardButton(Canvas& canvas, Rect r, const std::string& label, std::uint32_t face,
                bool hovered, double textSize) {
    TextCaptureScope off(false);
    const double inset = r.h >= kButtonHeight ? 3.5 : 3.0;
    const Rect buttonRect{r.x + inset, r.y + inset, r.w - inset * 2, r.h - inset * 2};
    ButtonStyle style;
    style.fill = face;
    button(canvas, buttonRect, label, hovered, false, style);
}

// Measure the button width.
// Time O(bytes), space O(bytes).
double buttonWidth(const std::string& label, double textSize, double padding) {
    return std::ceil(measure(label, textSize)) + padding;
}

/// Their flower, drawn by the painter the world draws it with, in its box.
/// Render the flower box.
/// Time O(T), space O(S).
void drawFlowerBox(MenuContext& ctx, Rect box, const FriendsState::Entry& entry) {
    Canvas& canvas = ctx.canvas;
    fillRound(canvas, box, 6.0, kDeep);
    fillRound(canvas, Rect{box.x + 3.0, box.y + 3.0, box.w - 6.0, box.h - 6.0}, 3.0, kFriendsSkin.fill);

    RemoteEntity flower;
    flower.kind = net::EntityKind::Player;
    flower.equippedSkinId = entry.skinId;
    flower.equipFlags = entry.equipFlags;
    flower.healthFraction = 1.0;
    flower.eyeX = 2.0;
    // Asked for until the server answers; the plain flower stands in.
    if (!entry.skinId.empty()) (void)ctx.net.requireSkin(entry.skinId);

    canvas.save();
    // Held to the box: a skin may reach well past the body it is drawn on.
    canvas.beginPath();
    canvas.rect(static_cast<float>(box.x + 3.0), static_cast<float>(box.y + 3.0),
                static_cast<float>(box.w - 6.0), static_cast<float>(box.h - 6.0));
    canvas.clip();
    canvas.translate(static_cast<float>(box.x + box.w * 0.5), static_cast<float>(box.y + box.h * 0.5));
    canvas.scale(static_cast<float>(kFlowerRadius / 25.0), static_cast<float>(kFlowerRadius / 25.0));
    ctx.renderer.drawFlowerBody(canvas, flower, ctx.timeSeconds);
    canvas.restore();
}

} // namespace

// Find the bounds of the friends panel.
// Time O(1), space O(1).
Rect FriendsPanel::bounds(int, int viewHeight) {
    const double room = static_cast<double>(viewHeight) - kMenuCornerY - 8.0;
    return {kMenuCornerX, kMenuCornerY, kPanelWidth, clamp(room, kPanelMinHeight, kPanelHeight)};
}

// Reset the friends panel.
// Time O(1), space O(1).
void FriendsPanel::reset() {
    scroll_ = {};
    form() = {};
}

// Render the friends panel.
// Time O(entries log entries + T), space O(entries + S) (amortized).
bool FriendsPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    const FriendsState& state = ctx.net.friends();
    Form& f = form();
    const double centreX = panel.x + panel.w * 0.5;

    // Somebody may have changed their skin or their petals since the last
    // list, which is not news enough to have been sent.
    if (!f.refreshed) {
        f.refreshed = true;
        ctx.net.sendChat("/friend-refresh");
    }
    // The question can outlive who it was about.
    if (f.asking != FriendAction::None &&
        std::none_of(state.friends.begin(), state.friends.end(),
                     // Check the entry against the requested name.
                     // Callback time O(bytes), space O(1).
                     [&](const FriendsState::Entry& entry) { return entry.name == f.member; })) {
        f.asking = FriendAction::None;
    }

    const bool blocks = f.page == Page::Blocks;
    const bool requests = f.page == Page::Requests;
    const std::string waiting = std::to_string(state.requests.size());
    std::vector<HitRegion> regions;

    panelCard(canvas, panel, kFriendsSkin);
    text(canvas, blocks ? "Block List" : requests ? "Friend Requests" : "Friends", centreX, panel.y + kTitleBaseline,
         cardText(kTitleSize, Align::Centre, Baseline::Alphabetic));
    const Rect closeRect = closeButtonRect(panel);
    panelClose(canvas, closeRect, closeRect.contains(mouse));
    regions.push_back({closeRect, FriendAction::Close, {}});

    const std::vector<FriendsState::Entry>& listed = blocks     ? state.blocked
                                                     : requests ? state.requests
                                                                : state.friends;
    const double headingBaseline = panel.y + kHeadingBaseline;
    const std::string heading =
        (blocks ? "Blocked (" : requests ? "Requests (" : "Friends (") + std::to_string(listed.size()) +
        ")";
    text(canvas, heading, centreX, headingBaseline,
         cardText(kListHeadingSize, Align::Centre, Baseline::Alphabetic));

    // --- the band ----------------------------------------------------------------

    const double inner = panel.bottom() - kMenuBorder;
    const Rect band{panel.x, headingBaseline + kBandGap, panel.w,
                    std::max(0.0, inner - kFooterHeight - (headingBaseline + kBandGap))};
    setFill(canvas, kFrame);
    canvas.fillRect(static_cast<float>(band.x), static_cast<float>(band.y), static_cast<float>(band.w),
                    static_cast<float>(band.h));

    std::vector<const FriendsState::Entry*> rows;
    for (const FriendsState::Entry& entry : listed)
        rows.push_back(&entry);
    // Whoever is starred first, then whoever is online, each by name.
    std::stable_sort(rows.begin(), rows.end(),
                     // Compare entries by star, presence and name.
                     // Callback time O(bytes), space O(bytes).
                     [](const FriendsState::Entry* a, const FriendsState::Entry* b) {
                         if (a->starred != b->starred) return a->starred;
                         if (a->online != b->online) return a->online;
                         return lowerCase(a->name) < lowerCase(b->name);
                     });

    const double contentHeight = kRowLead * 2 + static_cast<double>(rows.size()) * kRowPitch;
    scroll_.contentHeight = contentHeight;
    scroll_.viewHeight = band.h;
    const double maxScroll = std::max(0.0, contentHeight - band.h);
    const bool scrollable = maxScroll > 0.0;
    const Rect track{panel.right() - kThumbRight - kThumbWidth, band.y + kThumbInset, kThumbWidth,
                     std::max(0.0, band.h - kThumbInset * 2)};
    const Rect grab{track.x - 6.0, band.y, track.w + 12.0, band.h};
    const double thumbHeight =
        std::min(track.h, std::max(kThumbMinHeight, track.h * band.h / std::max(1.0, contentHeight)));

    if (panel.contains(mouse)) scroll_.offset -= ctx.wheel() * kWheelStep;
    scroll_.offset -=
        touchScroll(ctx.window, Rect{band.x, band.y, grab.x - band.x, band.h}, scrollable);
    if (ctx.pressed() && scrollable && grab.contains(mouse)) {
        f.dragging = true;
        f.dragY = mouse.y;
        f.dragOffset = scroll_.offset;
    }
    if (!ctx.window.mouseDown(MouseButton::Left)) f.dragging = false;
    if (f.dragging) {
        scroll_.offset =
            f.dragOffset + (mouse.y - f.dragY) / std::max(1.0, track.h - thumbHeight) * maxScroll;
    }
    scroll_.offset = clamp(scroll_.offset, 0.0, maxScroll);

    const Rect listView{band.x, band.y + kRowLead * 0.5, band.w, std::max(0.0, band.h - kRowLead)};
    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(listView.x), static_cast<float>(listView.y),
                static_cast<float>(listView.w), static_cast<float>(listView.h));
    canvas.clip();
    // While the footer is asking, only the footer answers.
    const bool pointing =
        listView.contains(mouse) && !grab.contains(mouse) && f.asking == FriendAction::None;

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const FriendsState::Entry& entry = *rows[i];
        const Rect row{panel.x + kMenuBorder,
                       band.y + kRowLead + static_cast<double>(i) * kRowPitch - scroll_.offset,
                       panel.w - kMenuBorder * 2, kRowPitch};
        if (row.bottom() < band.y || row.y > band.bottom()) continue;
        const double midY = row.y + row.h * 0.5;

        // Buttons from the right, so the name takes what they leave.
        double right = panel.right() - kRowButtonRight;
        // Add a button to the row.
        // Callback time O(bytes + pixels), space O(bytes + pixels).
        const auto rowButton = [&](const char* label, std::uint32_t face, std::uint32_t rim,
                                   FriendAction action) {
            const double w = buttonWidth(label, kRowButtonTextSize, 20.0);
            const Rect r{right - w, midY - kRowButtonHeight * 0.5, w, kRowButtonHeight};
            cardButton(canvas, r, label, face, pointing && r.contains(mouse), kRowButtonTextSize);
            if (pointing) regions.push_back({r, action, entry.name});
            right = r.x - kRowButtonGap;
        };
        if (blocks) {
            rowButton("Unblock", kAcceptFace, kAcceptRim, FriendAction::Unblock);
        } else if (requests) {
            rowButton("Decline", kCloseFace, kCloseRim, FriendAction::Decline);
            rowButton("Accept", kAcceptFace, kAcceptRim, FriendAction::Accept);
        } else {
            rowButton("Unfriend", kCloseFace, kCloseRim, FriendAction::Unfriend);
            rowButton("Block", kCloseFace, kCloseRim, FriendAction::Block);
            // Nobody hears a whisper to somebody who is not here.
            if (entry.online) rowButton("DM", kThumb, kDeep, FriendAction::Whisper);
            // Only an online friend can be pulled into the squad.
            if (entry.online) rowButton("Squad", kAcceptFace, kAcceptRim, FriendAction::Squad);
            rowButton("View", kThumb, kDeep, FriendAction::View);

            const Rect star{panel.x + kStarX - 14.0, midY - 14.0, 28.0, 28.0};
            const bool over = pointing && star.contains(mouse);
            fillStar(canvas, {panel.x + kStarX, midY}, kStarRadius + 2.0, kDeep);
            fillStar(canvas, {panel.x + kStarX, midY}, kStarRadius,
                     entry.starred ? kStarOn : over ? kPaper : kFriendsSkin.fill);
            if (pointing) regions.push_back({star, FriendAction::Star, entry.name});
        }

        // A row with no star starts where the star would have been.
        const bool starred = f.page == Page::Friends;
        const double shift = starred ? 0.0 : kFlowerX - 18.0;
        const Rect flowerBox{panel.x + kFlowerX - shift, midY - kFlowerBox * 0.5, kFlowerBox,
                             kFlowerBox};
        drawFlowerBox(ctx, flowerBox, entry);

        const double nameX = panel.x + kNameX - shift;
        const double nameRoom = std::max(20.0, right - 6.0 - nameX);
        std::string detail;
        if (requests)
            detail = "wants to be friends";
        else if (!blocks)
            detail = !entry.online ? "Offline" : entry.location.empty() ? "Online" : entry.location;
        const double nameY = detail.empty() ? midY : midY - 9.0;
        styledName(canvas, ellipsize(entry.name, kNameSize, nameRoom), nameX, nameY + kMiddleNudge,
                   cardText(kNameSize), entry.nameStyle, ctx.timeSeconds);
        if (!detail.empty()) {
            double detailX = nameX;
            if (starred) {
                const std::uint32_t dot = entry.online ? kOnlineDot : kOfflineDot;
                disc(canvas, {nameX + kDotRadius + 1.0, midY + 12.0}, kDotRadius, dot, borderOf(dot),
                     1.5);
                detailX += kDotRadius * 2.0 + 7.0;
            }
            textAtAlpha(canvas, ellipsize(detail, kDetailSize, nameRoom - (detailX - nameX)), detailX,
                        midY + 12.0 + kMiddleNudge, cardText(kDetailSize), 0.9);
        }
    }

    if (rows.empty()) {
        textAtAlpha(canvas,
                    blocks     ? "You have not blocked anyone"
                    : requests ? "No friend requests"
                               : "No friends added yet",
                    centreX,
                    band.y + 28.0, cardText(14.0, Align::Centre), 0.75);
    }
    canvas.restore();

    if (scrollable && track.h > 0.0) {
        const Rect thumb{track.x, track.y + scroll_.offset / maxScroll * (track.h - thumbHeight),
                         track.w, thumbHeight};
        fillRound(canvas, thumb, kThumbWidth * 0.5, kThumb);
    }

    // --- footer --------------------------------------------------------------------

    const double buttonY = inner - kFooterHeight * 0.5 - kButtonHeight * 0.5;
    // Add a button to the footer.
    // Callback time O(bytes + pixels), space O(bytes + pixels).
    const auto footerButton = [&](double x, double w, const std::string& label, std::uint32_t face,
                                  std::uint32_t rim, FriendAction action) {
        const Rect r{x, buttonY, w, kButtonHeight};
        cardButton(canvas, r, label, face, r.contains(mouse), kFooterTextSize);
        regions.push_back({r, action, {}});
    };
    Rect field{};
    if (f.asking != FriendAction::None) {
        const std::string yes = f.asking == FriendAction::Block ? "Block" : "Unfriend";
        const double yesWidth = buttonWidth(yes, kFooterTextSize, 37.0);
        const double noWidth = buttonWidth("Cancel", kFooterTextSize, 37.0);
        const double yesX = panel.right() - kButtonMargin - yesWidth;
        footerButton(yesX, yesWidth, yes, kCloseFace, kCloseRim, FriendAction::Confirm);
        footerButton(yesX - kButtonGap - noWidth, noWidth, "Cancel", kFrame, kThumb,
                     FriendAction::Cancel);
        text(canvas,
             ellipsize(yes + " " + f.member + "?", kFooterTextSize,
                       yesX - noWidth - kButtonGap * 2.0 - panel.x - kButtonMargin),
             panel.x + kButtonMargin + 4.0, buttonY + kButtonHeight * 0.5 + kMiddleNudge,
             cardText(kFooterTextSize));
    } else {
        // The two lists the card is not showing. Requests turns green while
        // somebody is waiting.
        double x = panel.x + kButtonMargin;
        // Add a page button.
        // Callback time O(bytes + pixels), space O(bytes + pixels).
        const auto pageButton = [&](const std::string& label, FriendAction action, bool lit) {
            const double w = buttonWidth(label, kFooterTextSize, 37.0);
            footerButton(x, w, label, lit ? kAcceptFace : kFrame, lit ? kAcceptRim : kThumb, action);
            x += w + kButtonGap;
        };
        if (f.page != Page::Friends) pageButton("Friends", FriendAction::ShowFriends, false);
        if (!requests) {
            pageButton("Requests (" + waiting + ")", FriendAction::ShowRequests,
                       !state.requests.empty());
        }
        if (!blocks) pageButton("Block List", FriendAction::ShowBlocks, false);

        // The rest of the row is a name, and what to do with it.
        const double submitX = panel.right() - kButtonMargin - kSubmitWidth;
        field = Rect{x, buttonY, submitX - kButtonGap - x, kButtonHeight};
        inputField(canvas, field, f.name, blocks ? "Username to block" : "Username to add",
                   f.nameState.focused, ctx.timeSeconds, &f.nameState);
        const std::uint32_t submitFace = blocks ? kCloseFace : kAccent;
        footerButton(submitX, kSubmitWidth, blocks ? "Block" : "Add", submitFace,
                     borderOf(submitFace), FriendAction::Submit);
    }

    // --- actions -------------------------------------------------------------------

    // Submit the typed name.
    // Callback time O(bytes + frames), space O(bytes).
    const auto submitName = [&] {
        const std::string name = trimmed(f.name);
        if (name.empty()) {
            f.nameState.focusAtEnd(f.name, ctx.timeSeconds);
            return;
        }
        ctx.net.sendChat((blocks ? "/block " : "/friend ") + name);
        f.name.clear();
        f.nameState.focusAtEnd(f.name, ctx.timeSeconds);
    };
    // Confirm the pending question.
    // Callback time O(bytes + frames), space O(bytes).
    const auto confirm = [&] {
        ctx.net.sendChat((f.asking == FriendAction::Block ? "/block " : "/unfriend ") + f.member);
        f.asking = FriendAction::None;
    };

    if (field.w > 0.0 && !(ctx.pressed() && closeRect.contains(mouse))) {
        trackTextMouse(ctx.window, f.nameState, field, inputFieldRun(field, f.name, f.nameState), f.name,
                       ctx.timeSeconds);
        if (field.contains(mouse)) ctx.window.setCursorShape(CursorShape::Text);
    }
    if (f.asking != FriendAction::None) {
        // Enter answers yes and Escape no, as the guild card's questions do.
        ctx.wantsText = true;
        if (ctx.window.keyPressed(Key::Enter))
            confirm();
        else if (ctx.window.keyPressed(Key::Escape))
            f.asking = FriendAction::None;
    } else if (f.nameState.focused) {
        ctx.wantsText = true;
        TextEditOptions typing;
        typing.maxBytes = kUsernameLimit;
        typing.asciiOnly = true;
        editText(ctx.window, f.name, f.nameState, ctx.timeSeconds, typing);
        if (ctx.window.keyPressed(Key::Enter))
            submitName();
        else if (ctx.window.keyPressed(Key::Escape))
            f.nameState.blur();
    }

    // --- clicks --------------------------------------------------------------------

    if (!ctx.released()) return true;
    for (const HitRegion& region : regions) {
        if (!region.rect.contains(mouse)) continue;
        switch (region.action) {
            case FriendAction::Close:
                return false;
            case FriendAction::Submit:
                submitName();
                break;
            case FriendAction::ShowFriends:
            case FriendAction::ShowRequests:
            case FriendAction::ShowBlocks:
                f.page = region.action == FriendAction::ShowRequests ? Page::Requests
                         : region.action == FriendAction::ShowBlocks ? Page::Blocks
                                                                     : Page::Friends;
                f.name.clear();
                f.nameState.blur();
                scroll_.offset = 0;
                break;
            case FriendAction::Star:
                ctx.net.sendChat("/friend-star " + region.member);
                break;
            case FriendAction::View:
                ctx.net.sendChat("/profile " + region.member);
                break;
            case FriendAction::Whisper:
                ctx.whisperTo = region.member;
                break;
            case FriendAction::Squad:
                ctx.net.sendChat("/squad invite " + region.member);
                break;
            case FriendAction::Block:
            case FriendAction::Unfriend:
                f.asking = region.action;
                f.member = region.member;
                f.nameState.blur();
                break;
            case FriendAction::Accept:
                ctx.net.sendChat("/friend-accept " + region.member);
                break;
            case FriendAction::Decline:
                ctx.net.sendChat("/friend-decline " + region.member);
                break;
            case FriendAction::Unblock:
                ctx.net.sendChat("/unblock " + region.member);
                break;
            case FriendAction::Confirm:
                confirm();
                break;
            case FriendAction::Cancel:
                f.asking = FriendAction::None;
                break;
            case FriendAction::None:
                break;
        }
        break;
    }
    return true;
}

} // namespace flix
