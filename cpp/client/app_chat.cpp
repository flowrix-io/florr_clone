// The chat box: the transcript, the line being typed, and the commands that
// can be typed into it.
//
// One box on two screens. The title screen and the game draw the same input
// slot from the same layout numbers and edit it through the same key handler,
// so the two cannot drift apart -- which is what titleChatBox() and
// drawChatField() are for.
//
// The transcript is where the server's markup lands. A line arrives as text
// with tags in it, parseMarkup (shared/game/markup.h) turns those back into
// styled runs behind the channel's own "[Squad] name:" tag, and
// layoutChatMessage() flows the runs into the column -- breaking between
// words, and inside a word that will not fit a line of its own.
//
// While the box is open it sits on a dark see-through panel under a strip of
// channel tabs. Each tab's checkbox says whether that channel's lines are
// shown; its name picks the channel Enter sends to, which the open line
// carries at its head as "[Local]". The server's own lines belong to no tab.
//
// handleClientCommand() is the other half of the box: the commands the server
// has no say in -- two panel toggles and a local render override. Everything
// else typed here, squad, guild and whisper lines included, is sent and
// answered by the server.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/afk_view.h"
#include "client/app.h"
#include "client/chat_channels.h"
#include "client/chat_format.h"
#include "client/console_log.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <utility>

#include "client/ui/command_match.h"
#include "client/ui/draw.h"
#include "client/ui/menu_style.h"
#include "client/ui/remote_image.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "client/ui/touch_scroll.h"
#include "shared/core/text.h"
#include "shared/game/chat_images.h"
#include "shared/game/html_entities.h"
#include "shared/game/markup.h"
#include "shared/game/rarity.h"

namespace flix {

using namespace flix::ui;

namespace {

// The box is pinned to the bottom-left corner, so every height here is
// measured up from the BOTTOM of the window.
//
// The panel the transcript sits on while the box is open. Its left edge is
// the tab strip's too.
constexpr double kChatX = 96.0;
constexpr double kChatPanelWidth = 558.0;
constexpr double kChatPanelUp = 349.0;  ///< top of the panel, from the bottom edge
constexpr double kChatPanelDown = 49.0; ///< bottom of the panel, from the bottom edge
constexpr double kChatPanelRadius = 4.0;
/// Black at this alpha, for the panel and every tab alike.
constexpr double kChatPlateAlpha = 0.3;
/// From the panel's edge to the text, either side.
constexpr double kChatTextInset = 4.0;
constexpr double kChatTextSize = 14.0;
/// Every row, wrapped or not, is this far from the next: there is no extra
/// gap between messages.
constexpr double kChatLineHeight = 19.6;
constexpr double kChatDeleteWidth = 56.0;
constexpr double kChatDeleteHeight = 16.0;
constexpr double kChatDeleteConfirmSeconds = 4.0;
/// The newest row's baseline, up from the panel's bottom.
constexpr double kChatLastBaselineUp = 8.0;
/// The oldest row's baseline when scrolled all the way back, down from the
/// panel's top.
constexpr double kChatFirstBaselineDown = 17.0;

/// The channel strip over the panel.
constexpr double kChatTabsUp = 378.0; ///< top of the strip, from the bottom edge
constexpr double kChatTabHeight = 24.0;
constexpr double kChatTabGap = 8.4;
constexpr double kChatTabRadius = 3.0;
constexpr double kChatTabLabelSize = 14.0;
/// The label's pen, from the tab's left edge; the checkbox is everything
/// before it.
constexpr double kChatTabLabelX = 25.0;
constexpr double kChatTabPadRight = 4.6;
constexpr double kChatTabBaselineDown = 17.0;
constexpr double kChatCheckInset = 3.7;
constexpr double kChatCheckSize = 16.6;
/// The checkbox's dark edge; a ticked one is filled light inside it.
constexpr double kChatCheckEdge = 2.5;
constexpr std::uint32_t kChatCheckFrame = 0x333333u;
constexpr std::uint32_t kChatCheckFill = 0xDDDDDDu;

/// The input, under the panel's left edge. Its bottom sits 20 up; the panel
/// and the strip sit on top of it, so a change to its height moves them too.
constexpr double kChatFieldX = 100.0;
constexpr double kChatFieldUp = 44.0; ///< top of the input, from the bottom edge
constexpr double kChatFieldWidth = 257.0;
constexpr double kChatFieldHeight = 24.0;

/// A sender's name on Local and on the server's own named lines.
constexpr std::uint32_t kChatAuthorGrey = 0xBBBBBBu;

/// A posted picture: no wider than the column, no taller than this, and never
/// scaled up -- the reference's `max-width: 100%; max-height: 200px`.
constexpr double kChatImageMaxHeight = 200.0;
/// Above and below a picture, its `margin: 4px 0`.
constexpr double kChatImageMargin = 4.0;
/// The plate under <code> and <pre>: black, a little denser than the panel's
/// own, so it still reads on the open panel.
constexpr double kChatCodeAlpha = 0.45;
constexpr double kChatCodePad = 2.0;
constexpr double kChatCodeRadius = 3.0;

// Admin is visible as a transcript filter for everyone and sendable only to
// full admins. Enter uses the existing server-validated announce command.
static_assert((1u << kTabAdmin) == kChatAdminChannel && (1u << kChatTabCount) - 1u == kChatChannelsAll);

struct ChatTabStyle {
    const char* label;
    std::uint32_t colour;
};
constexpr ChatTabStyle kChatTabStyles[kChatTabCount] = {
    {"Local", 0xFFFFFFu},
    {"Global", 0xFFE65Du},
    {"Squad", 0xFF94C9u},
    {"Guild", 0x1FDBDEu},
    {"Whisper", 0x6666FFu},
    // Legendary's red, so an announcement stands out from every player's line.
    {"Admin", kRarityColors[rarityIndex(Rarity::Legendary)]},
};

/// The tab a channel's lines are filed under, or -1 for the server's own,
/// which no tab hides.
/// Find the tab for a chat message.
/// Time O(1), space O(1).
int chatTabOf(net::ChatChannel channel) {
    switch (channel) {
        case net::ChatChannel::Local:
            return kTabLocal;
        case net::ChatChannel::Admin:
            return kTabAdmin;
        case net::ChatChannel::Global:
            return kTabGlobal;
        case net::ChatChannel::Squad:
            return kTabSquad;
        case net::ChatChannel::Guild:
            return kTabGuild;
        case net::ChatChannel::Whisper:
        case net::ChatChannel::WhisperSent:
            return kTabWhisper;
        case net::ChatChannel::System:
            break;
    }
    return -1;
}

/// The tag at the head of the open line: the channel Enter sends to, and on
/// Whisper who it goes to once anybody is known.
/// Get the channel prefix for a message.
/// Time O(bytes), space O(bytes).
ui::InputPrefix chatPrefix(int tab, const std::string& whisperPartner) {
    const ChatTabStyle& style = kChatTabStyles[tab];
    if (tab == kTabWhisper && !whisperPartner.empty()) {
        return {"[To " + whisperPartner + "]", style.colour};
    }
    return {std::string("[") + style.label + "]", style.colour};
}

/// The bare words that switch the channel Enter sends to, in strip order.
/// Only bare: "/squad invite bob" is the squad's own command and still goes to
/// the server, as "/local hi" goes there to be said once on Local. None for
/// the Admin tab, which is not a place to send.
constexpr const char* kChatSwitchCommands[kChatTabCount] = {
    "/local", "/global", "/squad", "/guild", "/whisper", nullptr,
};

/// The tab a line switches to, or -1 when it is not one of those words alone.
/// Case and surrounding spaces do not matter -- a completed command arrives
/// with a space after it.
/// Identify the channel selected by the command.
/// Time O(bytes), space O(bytes).
int chatSwitchTarget(const std::string& line) {
    const std::size_t first = line.find_first_not_of(' ');
    if (first == std::string::npos) return -1;
    const std::size_t last = line.find_last_not_of(' ');
    const std::string word = lowerCase(line.substr(first, last - first + 1));
    for (int tab = 0; tab < kChatTabCount; ++tab) {
        if (kChatSwitchCommands[tab] != nullptr && word == kChatSwitchCommands[tab]) return tab;
    }
    return -1;
}

/// The server's cap on one chat message, in bytes; past it the line is cut.
constexpr std::size_t kServerChatBytes = 200;
/// What the box itself lets be typed.
constexpr std::size_t kChatDraftBytes = 180;
/// How many sent lines Up/Down can walk back through.
constexpr std::size_t kChatHistoryLines = 50;
/// The suggestion list replaces the message column; these are its own metrics.
constexpr double kChatSuggestionRowHeight = 23.0; // 4px padding, a 15px line, 4px
constexpr double kChatSuggestionSize = 13.0;
/// One notch of the wheel, in pixels of transcript.
constexpr double kChatWheelStep = 42.0;

// -- the format bar ------------------------------------------------------------
//
// The bottom of the open chat box, over the input line: a row showing the
// draft as the transcript will draw it, and a row of controls under it. Put up
// and taken down by an "Aa" toggle at the line's right end. While it is up the
// transcript ends above it rather than running behind it.

constexpr double kChatFormatToggleGap = 6.0;
constexpr double kChatFormatToggleWidth = 30.0;
constexpr double kChatFormatPad = 4.0;
constexpr double kChatFormatRowHeight = 22.0;
constexpr double kChatFormatGap = 4.0;
/// Between the styles, the swatches and Image/Clear.
constexpr double kChatFormatGroupGap = 12.0;
constexpr double kChatFormatSwatch = 16.0;
constexpr double kChatFormatLabelSize = 13.0;
/// The B, I and U buttons, which are square.
constexpr double kChatFormatLetterWidth = 26.0;
constexpr double kChatFormatButtonRadius = 3.0;
/// The preview row's plate: the same ink as a <code> plate, a shade under it.
constexpr double kChatFormatPreviewAlpha = 0.25;
constexpr std::uint32_t kChatFormatHintGrey = 0xBBBBBBu;

/// What each of the bar's buttons does, in App::chatFormatChips_ order.
constexpr ChatFormat kChatFormatChipActions[] = {
    ChatFormat::Bold,  ChatFormat::Italic, ChatFormat::Underline, ChatFormat::Code,
    ChatFormat::Blink, ChatFormat::Image,  ChatFormat::Clear,
};
constexpr const char* kChatFormatChipLabels[] = {
    "B", "I", "U", "Code", "Blink", "Image", "Clear",
};
constexpr std::size_t kChatFormatChipCount = 7;
/// B, I, U, Code and Blink come before the swatches; Image and Clear after.
constexpr std::size_t kChatFormatStyleChips = 5;
static_assert(sizeof(kChatFormatChipActions) / sizeof(kChatFormatChipActions[0]) ==
              kChatFormatChipCount);
static_assert(kChatFormatColourCount == 8, "App::chatFormatSwatches_ holds one rect per colour");

struct ChatFormatBarLayout {
    Rect toggle;
    /// The whole band, along the bottom of the transcript's plate.
    Rect bar;
    Rect preview;
    std::array<Rect, kChatFormatChipCount> chips{};
    std::array<Rect, kChatFormatColourCount> swatches{};
};

/// Laid out from the input line, which is where both screens anchor the box.
/// Lay out the chat formatting toolbar.
/// Time O(bytes), space O(bytes).
ChatFormatBarLayout chatFormatBarLayout(Rect field) {
    ChatFormatBarLayout layout;
    layout.toggle = {field.right() + kChatFormatToggleGap, field.y, kChatFormatToggleWidth, field.h};

    const double plateBottom = field.y + kChatFieldUp - kChatPanelDown;
    const double height = kChatFormatPad * 3 + kChatFormatRowHeight * 2;
    layout.bar = {kChatX, plateBottom - height, kChatPanelWidth, height};
    const double x = layout.bar.x + kChatFormatPad;
    const double inner = layout.bar.w - kChatFormatPad * 2;
    layout.preview = {x, layout.bar.y + kChatFormatPad, inner, kChatFormatRowHeight};

    const double y = layout.preview.bottom() + kChatFormatPad;
    double at = x;
    // Place the next item on the chat row.
    // Callback time O(bytes), space O(bytes).
    const auto place = [&](std::size_t i) {
        const ChatFormat action = kChatFormatChipActions[i];
        const bool letter = action == ChatFormat::Bold || action == ChatFormat::Italic ||
                            action == ChatFormat::Underline;
        const double w = letter ? kChatFormatLetterWidth
                                : measure(kChatFormatChipLabels[i], kChatFormatLabelSize) + 16.0;
        layout.chips[i] = {at, y, w, kChatFormatRowHeight};
        at += w + kChatFormatGap;
    };
    for (std::size_t i = 0; i < kChatFormatStyleChips; ++i)
        place(i);
    at += kChatFormatGroupGap - kChatFormatGap;
    const double swatchY = y + (kChatFormatRowHeight - kChatFormatSwatch) * 0.5;
    for (std::size_t i = 0; i < kChatFormatColourCount; ++i) {
        layout.swatches[i] = {at, swatchY, kChatFormatSwatch, kChatFormatSwatch};
        at += kChatFormatSwatch + kChatFormatGap;
    }
    at += kChatFormatGroupGap - kChatFormatGap;
    for (std::size_t i = kChatFormatStyleChips; i < kChatFormatChipCount; ++i)
        place(i);
    return layout;
}

/// One of the bar's buttons, in the chat's own chrome: the channel tabs' dark
/// see-through plate, lit on hover the way the command list lights its row.
/// Render a chat formatting button.
/// Time O(1), space O(1).
void chatFormatButton(Canvas& canvas, Rect r, bool lit) {
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                     static_cast<float>(r.h), static_cast<float>(kChatFormatButtonRadius));
    setFill(canvas, kInk, kChatPlateAlpha);
    canvas.fill();
    if (lit) {
        setFill(canvas, kPaper, 0.15);
        canvas.fill();
    }
}

/// The slash commands the box offers, in the order the list shows them: the
/// reference's table (src/chat.ts, in git history at d47055a7), grown with
/// what this client and its server added since and pruned of what neither
/// answers.
///
/// Admin and moderator rows are carried in the same table and filtered at
/// draw time by matchChatCommands: they are offered only to a client the
/// server has told is admin, or a chat moderator -- whose rows admins are
/// offered too, as they can run them.
enum class CommandRole : std::uint8_t { Everyone, Moderator, Admin };

struct ChatCommand {
    const char* command;
    const char* description;
    CommandRole role;
};

/// The table's own shorthand for the roles.
constexpr CommandRole kForAll = CommandRole::Everyone;
constexpr CommandRole kForMods = CommandRole::Moderator;
constexpr CommandRole kForAdmins = CommandRole::Admin;

constexpr ChatCommand kChatCommands[] = {
    {"/help", "Show available commands", kForAll},
    {"/biome", "Show the most populated biome", kForAll},
    {"/boss-timers", "Show each biome's eternal/apex cooldown", kForAll},
    {"/players-online", "Show how many players are online", kForAll},
    {"/rot-speed", "Set petal rotation from 0 (0.75 rad/s) to 1 (2.5 rad/s)", kForAll},
    {"/profile", "Show a player's level, stats, loadout and inventory: /profile [username]", kForAll},
    {"/friend", "Send a friend request, or accept theirs: /friend <player>", kForAll},
    {"/friend-accept", "Accept a friend request: /friend-accept <player>", kForAll},
    {"/friend-decline", "Decline a friend request: /friend-decline <player>", kForAll},
    {"/friend-star", "Star or unstar a friend, who can see your private profile", kForAll},
    {"/friend-list", "List your friends", kForAll},
    {"/friend-menu", "Toggle the friends menu", kForAll},
    {"/unfriend", "Remove a friend: /unfriend <player>", kForAll},
    {"/block", "Stop seeing a player's messages: /block <player>", kForAll},
    {"/unblock", "See a blocked player's messages again: /unblock <player>", kForAll},
    {"/block-list", "List the players you blocked", kForAll},
    {"/admin createpoll", "Open the standalone poll creator", kForAdmins},
    {"/admin history", "Open the admin log: every admin command run: /admin history [filter]",
     kForAdmins},
    {"/admin save", "Save player progress", kForAdmins},
    {"/admin list-players", "List online players", kForAdmins},
    {"/admin list-sockets", "List connected sockets", kForAdmins},
    {"/admin cluster", "Link this server to another: /admin cluster help", kForAdmins},
    {"/admin shards", "Which server has which biome: /admin shards [assign|unassign|move|balance]",
     kForAdmins},
    {"/admin set_max_enemies", "Set max enemy count", kForAdmins},
    {"/admin set_bot_count", "Set bot count (0-100, or \"default\")", kForAdmins},
    {"/admin spawn", "Spawn a mob: /admin spawn <mob> <rarity> [x y] [amount] [stack]", kForAdmins},
    {"/admin triggerspawn", "Make a biome spawn its own mob now: /admin triggerspawn [biome] [rarity]",
     kForAdmins},
    {"/admin killall", "Kill all wild mobs (pets left intact)", kForAdmins},
    {"/admin spawn_npc",
     "Any mob as an NPC where you stand: /admin spawn_npc <mob> [rarity] [players|hostile|neutral]",
     kForAdmins},
    {"/admin clear_npcs", "Remove every NPC an admin spawned", kForAdmins},
    {"/admin fixnpc", "Put the map's NPCs back where they belong", kForAdmins},
    {"/admin bots", "What the bot population is doing", kForAdmins},
    {"/admin squads", "Who the loot rule pools together", kForAdmins},
    {"/admin apex", "Apex mobs alive, and who is in the Trial Grounds", kForAdmins},
    {"/admin trials", "Who is in the Trial Grounds, and apex mobs alive", kForAdmins},
    {"/admin start_waves", "Open a rift to wave survival: /admin start_waves [biome] [starting wave]",
     kForAdmins},
    {"/admin stop_waves", "Close the wave rift and bring everyone back", kForAdmins},
    {"/admin set_skin", "Set a player's skin: /admin set_skin <player> <skin|none>", kForAdmins},
    {"/admin teleport", "Teleport a player", kForAdmins},
    {"/admin tp", "Teleport a player (shorthand)", kForAdmins},
    {"/admin teleport_all", "Teleport every player and bot: /admin teleport_all <x> <y>", kForAdmins},
    {"/admin tpall", "Teleport every player (shorthand)", kForAdmins},
    {"/admin teleport_bots", "Teleport every bot only: /admin teleport_bots <x> <y>", kForAdmins},
    {"/admin tpbots", "Teleport every bot only (shorthand)", kForAdmins},
    {"/admin corrupt",
     "Toggle corruption (fights players anywhere): /admin corrupt <player> [on|off|toggle]",
     kForAdmins},
    {"/admin god", "Make yourself invulnerable: /admin god [on|off|toggle]", kForAdmins},
    {"/admin kill", "Kill a player, a bot, or all eligible players: /admin kill <player|all>",
     kForAdmins},
    {"/admin revive", "Revive fallen players: /admin revive <player|all>", kForAdmins},
    {"/admin kick", "Send a player back to the title screen: /admin kick <player>", kForAdmins},
    {"/admin generate_code", "Generate a star code", kForAdmins},
    {"/admin gen_code", "Generate a star code (shorthand)", kForAdmins},
    {"/admin list_codes", "List all generated codes", kForAdmins},
    {"/admin delete_code", "Delete a code", kForAdmins},
    {"/admin notification", "Create a notification", kForAdmins},
    {"/admin universal", "Universal: status | list | spawn [mob|random] in Ultra zones (72h)",
     kForAdmins},
    {"/admin notify", "Create a notification (shorthand)", kForAdmins},
    {"/admin clear_notifications", "Clear all notifications", kForAdmins},
    {"/admin clear_notifs", "Clear notifications (shorthand)", kForAdmins},
    {"/admin arena gui", "Open the visual arena editor", kForAdmins},
    {"/admin arena", "Host games: bring/return/map/empty/build/wall/floor/pvp", kForAdmins},
    {"/admin phase", "Toggle walking through walls: [on|off|toggle]", kForAdmins},
    {"/admin give_xp", "Give XP: <amount> [username], default yourself", kForAdmins},
    {"/admin alt", "Replace level and inventory with level-289 alt kit: [username]", kForAdmins},
    {"/admin give",
     "Give petals: /admin give <player> <item> <rarity> [amount], or /admin give all <rarity> <amount> [player] [--exclude <petal> ...]",
     kForAdmins},
    {"/admin take", "Take petals: /admin take <player> <petal> <rarity|all> [amount|all]", kForAdmins},
    {"/admin grant_admin",
     "Lend a player the admin console until they respawn: /admin grant_admin <player> [tier]",
     kForAdmins},
    {"/admin revoke_admin", "Take back a temporary admin grant: /admin revoke_admin <player>",
     kForAdmins},
    {"/admin list_admins", "List active temporary admin grants and banned admins", kForAdmins},
    {"/admin ban_admin", "Bar a lower-tier admin from admin powers: /admin ban_admin <player>",
     kForAdmins},
    {"/admin unban_admin", "Give a banned admin their powers back: /admin unban_admin <player>",
     kForAdmins},
    {"/admin promote_admin",
     "Raise a lower-tier admin, up to your tier: /admin promote_admin <player> [tier]", kForAdmins},
    {"/admin demote_admin", "Lower a lower-tier admin's tier: /admin demote_admin <player> [tier]",
     kForAdmins},
    {"/admin rename", "Change an account's username (tier 1): /admin rename <player> <new name>",
     kForAdmins},
    {"/admin mute", "Bar a player from chat until unmuted: /admin mute <player>", kForAdmins},
    {"/admin unmute", "Let a muted player chat again: /admin unmute <player>", kForAdmins},
    {"/admin unmute_all", "Lift every mute on every account", kForAdmins},
    {"/admin mute_history",
     "Who muted and unmuted a player, and when (tier 1): /admin mute_history [player]", kForAdmins},
    {"/admin ban", "Bar an account from the game: /admin ban <player>", kForAdmins},
    {"/admin unban", "Let a banned account back in: /admin unban <player>", kForAdmins},
    {"/admin list_bans", "List banned accounts", kForAdmins},
    {"/admin grant_mod", "Make a player a chat moderator: /admin grant_mod <player>", kForAdmins},
    {"/admin revoke_mod", "Take chat moderator away: /admin revoke_mod <player>", kForAdmins},
    {"/admin list_mods", "List chat moderators", kForAdmins},
    {"/mod mute", "Bar a player from chat: /mod mute <player> [10s|10m|1h]", kForMods},
    {"/mod unmute", "Let a muted player chat again: /mod unmute <player>", kForMods},
    {"/mod muted", "List muted accounts", kForMods},
    {"/mod afk", "Send a player an AFK check (60s to finish it): /mod afk <player>", kForMods},
    {"/mod invis", "Go invisible to players (petals off, 2x speed, mobs ignore you); again to undo", kForMods},
    {"/mod sac", "Summon a running sacrifice in front of you (moderators: one every 32h)", kForMods},
    {"/mod terms", "The chat filter: what was changed here, and how to change it", kForMods},
    {"/mod terms list", "Every term the chat filter blocks, and the words it allows", kForMods},
    {"/mod terms block", "Block a term: /mod terms block <word> [word|start|anywhere]", kForMods},
    {"/mod terms unblock", "Stop blocking a term: /mod terms unblock <word>", kForMods},
    {"/mod terms allow", "Let through a word that holds a blocked term: /mod terms allow <word>",
     kForMods},
    {"/mod terms unallow", "Stop allowing a word: /mod terms unallow <word>", kForMods},
    {"/mod terms check", "What the chat filter says of a line: /mod terms check <text>", kForMods},
    {"/admin delete_guests", "Delete default guest accounts", kForAdmins},
    {"/admin block_guests", "Stop an ip hash making guests: /admin block_guests <ip hash|username>",
     kForAdmins},
    {"/admin unblock_guests",
     "Let an ip hash make guests again: /admin unblock_guests <ip hash|username>", kForAdmins},
    {"/admin list_guest_blocks", "List ip hashes blocked from making guests", kForAdmins},
    {"/admin block_signups",
     "Stop an ip hash making any account: /admin block_signups <ip hash|username>", kForAdmins},
    {"/admin unblock_signups",
     "Let an ip hash make accounts again: /admin unblock_signups <ip hash|username>", kForAdmins},
    {"/admin list_signup_blocks", "List ip hashes blocked from making any account", kForAdmins},
    {"/admin skin_votes",
     "Who voted on a skin, newest accounts first (tier 1): /admin skin_votes <skin id|name>",
     kForAdmins},
    {"/admin clear_skin_votes",
     "Take bombers' skin votes off (tier 1): /admin clear_skin_votes <username> [username...]",
     kForAdmins},
    {"/admin list_today_logins", "List accounts active in last 24h", kForAdmins},
    {"/admin list_active", "List accounts active in last 24h (shorthand)", kForAdmins},
    {"/cmd", "Execute server command (alias)", kForAdmins},
    {"/forcelocalplayerflags", "Set local player face/equip flags (client-only)", kForAll},
    {"/squad-create", "Create a new squad ([public|private])", kForAll},
    {"/squad-invite", "Invite a player to your squad", kForAll},
    {"/squad-find-public", "List joinable public squads", kForAll},
    {"/squad-join", "Join a public squad by its ID", kForAll},
    {"/squad-public", "Make your squad public (leader only)", kForAll},
    {"/squad-private", "Make your squad private (leader only)", kForAll},
    {"/squad-accept", "Accept a squad invite", kForAll},
    {"/squad-decline", "Decline a squad invite", kForAll},
    {"/squad-leave", "Leave your current squad", kForAll},
    {"/squad-info", "Show squad members", kForAll},
    {"/l", "Say something to the players who can see you", kForAll},
    {"/s", "Send a message to your squad", kForAll},
    {"/w", "Whisper to one player: /w <player> <message>", kForAll},
    {"/local", "Switch the chat to Local: the players who can see you", kForAll},
    {"/global", "Switch the chat to Global: everyone on the server", kForAll},
    {"/squad", "Switch the chat to your squad", kForAll},
    {"/guild", "Switch the chat to your guild", kForAll},
    {"/whisper", "Switch the chat to whispers, answering the last one", kForAll},
    {"/guild-create", "Create a new guild: /guild-create <tag> [name]", kForAll},
    {"/guild-invite", "Invite a player to your guild (leader or officer)", kForAll},
    {"/guild-accept", "Accept a guild invite", kForAll},
    {"/guild-decline", "Decline a guild invite", kForAll},
    {"/guild-leave", "Leave your current guild", kForAll},
    {"/guild-kick", "Kick a member from the guild (leader only)", kForAll},
    {"/guild-rename", "Rename your guild (leader only)", kForAll},
    {"/guild-description", "Set or clear your guild's description (leader or officer)", kForAll},
    {"/guild-promote", "Make a guild member an officer (leader only)", kForAll},
    {"/guild-demote", "Remove an officer's role (leader only)", kForAll},
    {"/guild-info", "Show guild members and status", kForAll},
    {"/guild-squad", "Invite online guildmates into a squad", kForAll},
    {"/guild-list", "List all guilds (id, name, members)", kForAll},
    {"/guild-menu", "Toggle the guild menu panel", kForAll},
    {"/g", "Send a message to your guild", kForAll},
    {"/admin guild_force_join", "Force a player into a guild", kForAdmins},
    {"/admin guild rename",
     "Change a guild tag (owner and tier 1): /admin guild rename <old tag> <new tag>", kForAdmins},
    {"/admin guild_list", "List all guilds", kForAdmins},
    {"/admin guild_info", "Show info for a guild by id", kForAdmins},
    {"/admin restart",
     "Restart selected biomes or schedule server restart: restart [<biome> ...|<N>(s|m|h)|cancel|status|list]",
     kForAdmins},
    {"/admin backup_db", "Back up the database: backup_db [list]", kForAdmins},
    {"/admin db", "Open the database editor (full admins): /admin db <key> [username]", kForAdmins},
    {"/admin gui", "Open the admin dashboard: players, bags, control, spawn, give, announce",
     kForAdmins},
    {"/admin control", "Steer another player's flower with your controls: /admin control <player>",
     kForAdmins},
    {"/admin release", "Give back the flower you are steering", kForAdmins},
    {"/admin announce", "A banner for every player (full admins): /admin announce <message>",
     kForAdmins},
    {"/admin update",
     "Back up DB, install latest build from GitHub, restart: update [now|<N>(s|m|h)|status|cancel]",
     kForAdmins},
    {"/admin change-maze", "Change the maze: change-maze [next|garden|desert|ocean|<dayNumber>]",
     kForAdmins},
    {"/admin sac_here", "Summon a running sacrifice in front of you", kForAdmins},
    {"/admin sacrifice", "Lay an Apex Sacrifice in Hel that runs away, or say where one is", kForAdmins},
    {"/level-from-string", "Show what level a player named <name> would roll", kForAll},
    {"/loadout-from-string", "Show the loadout a player named <name> would roll", kForAll},
};

/// The commands to offer for what has been typed, best first (see
/// ui::rankCommandMatches): the one typed exactly, then those it starts,
/// then those whose next word holds it, and only failing all of those, near
/// misses -- so a typo still finds its command.
/// Shared by the key handler and the draw pass so the highlighted row and the
/// completed text can never come from two different lists.
/// Find commands matching the chat input.
/// Time O(items + names + T), space O(names + items + S) (including rankCommandMatches()).
std::vector<const ChatCommand*> matchChatCommands(const std::string& typed, bool admin,
                                                  bool moderator) {
    std::vector<const ChatCommand*> offered;
    for (const ChatCommand& command : kChatCommands) {
        // The browser gates the admin rows on a `showAdminCommands`
        // localStorage flag; this client has no such store, so it gates them
        // on what the server actually said -- the admin flag that arrives with
        // the skin catalog, which a temporary grant re-sends. Listing them to
        // everyone would advertise a console most players cannot open.
        if (command.role == CommandRole::Admin && !admin) continue;
        if (command.role == CommandRole::Moderator && !admin && !moderator) continue;
        offered.push_back(&command);
    }
    std::vector<std::string> names;
    names.reserve(offered.size());
    for (const ChatCommand* command : offered)
        names.emplace_back(command->command);
    std::vector<const ChatCommand*> matches;
    for (const std::size_t index : ui::rankCommandMatches(typed, names)) {
        matches.push_back(offered[index]);
    }
    return matches;
}

/// One styled run of a transcript line, before it is laid out.
///
/// `italic`, `underline` and `blink` come from the line's markup; everything
/// in the transcript is already bold, so <b> -- which is what wraps every boss
/// announcement -- has no field of its own. That matches the reference, whose
/// chat box is font-weight:700 to begin with.
struct ChatToken {
    std::string text;
    double size = 14.0;
    std::uint32_t fill = kPaper;
    bool italic = false;
    bool underline = false;
    bool blink = false;
    /// A <br>: end the row here and start the next one.
    bool lineBreak = false;
    /// Set when this run continues the previous one's word rather than
    /// starting a new one, as the "lo" of `<b>Hel</b>lo` does. Without it the
    /// layout would insert a space at every style change.
    bool joinsPrevious = false;
    /// The <code>/<pre> element this run is in (see MarkupSpan::code), and
    /// whether it is a <pre>.
    int code = 0;
    bool pre = false;
    /// A loaded picture: its URL and natural size. A picture is a block --
    /// a row of its own, as tall as it is drawn.
    std::string image;
    double imageWidth = 0;
    double imageHeight = 0;
    /// Part of the name of the player who said the line.
    bool author = false;
};

/// The same run once it knows which row it is on and where along it.
struct ChatPlacedRun {
    std::string text;
    double x = 0;
    double size = 14.0;
    std::uint32_t fill = kPaper;
    bool italic = false;
    bool underline = false;
    bool blink = false;
    double width = 0;
    int code = 0;
    bool author = false;
};

/// One row of a laid-out message.
struct ChatRow {
    std::vector<ChatPlacedRun> runs;
    /// From the previous row's baseline to this one's. Text rows are all
    /// kChatLineHeight; a picture's row is as tall as the picture.
    double height = kChatLineHeight;
    /// A picture's row holds the picture and nothing else.
    std::string image;
    double imageWidth = 0;
    double imageHeight = 0;
    /// A row inside a <pre>, whose plate spans the whole column.
    bool pre = false;
};

// Measure the height of a chat message.
// Time O(rows), space O(1).
double messageHeight(const std::vector<ChatRow>& rows) {
    double height = 0;
    for (const ChatRow& row : rows)
        height += row.height;
    return height;
}

/// Erases the last whole UTF-8 sequence, so a cut never leaves half a
/// character behind.
/// Remove the last Unicode character.
/// Time O(bytes), space O(1).
void popCodepoint(std::string& value) {
    if (value.empty()) return;
    std::size_t at = value.size() - 1;
    while (at > 0 && (static_cast<unsigned char>(value[at]) & 0xC0) == 0x80)
        --at;
    value.erase(at);
}

/// Flows a message's runs into rows no wider than `width`.
///
/// The reference's message is a block of inline spans in a 270px column, so it
/// breaks between words; `word-wrap: break-word` then breaks INSIDE a word
/// that will not fit a line of its own, which is what the inner loop is for.
/// Wrap a message into chat rows.
/// Time O(n^3 + T), space O(tokens * bytes + S) (amortized).
std::vector<ChatRow> layoutChatMessage(const std::vector<ChatToken>& tokens, double width) {
    std::vector<ChatRow> rows;
    rows.emplace_back();
    double pen = 0;
    // Set while the last row was opened by a picture ending, and nothing has
    // landed on it since: a message that ends on a picture must not keep it.
    bool rowAfterPicture = false;

    for (const ChatToken& token : tokens) {
        // A <br> ends the row wherever it stands, including on an empty one --
        // "Public squads:<br/><br/>" is meant to leave a blank line.
        if (token.lineBreak) {
            rows.emplace_back();
            rows.back().pre = token.pre;
            pen = 0;
            rowAfterPicture = false;
            continue;
        }
        if (!token.image.empty()) {
            if (!rows.back().runs.empty() || !rows.back().image.empty()) rows.emplace_back();
            const double scale =
                std::min({1.0, width / token.imageWidth, kChatImageMaxHeight / token.imageHeight});
            ChatRow& row = rows.back();
            row.image = token.image;
            row.imageWidth = token.imageWidth * scale;
            row.imageHeight = token.imageHeight * scale;
            row.height = row.imageHeight + kChatImageMargin * 2;
            rows.emplace_back();
            pen = 0;
            rowAfterPicture = true;
            continue;
        }
        std::string word = token.text;
        if (word.empty()) continue;
        rowAfterPicture = false;
        // Place the next item on the chat row.
        // Callback time O(bytes), space O(bytes) (amortized).
        const auto place = [&](const std::string& run, double x) {
            rows.back().runs.push_back({run, x, token.size, token.fill, token.italic, token.underline,
                                        token.blink, measure(run, token.size), token.code, token.author});
            if (token.pre) rows.back().pre = true;
        };
        double gap = (rows.back().runs.empty() || token.joinsPrevious) ? 0.0 : measure(" ", token.size);
        if (!rows.back().runs.empty() && pen + gap + measure(word, token.size) > width) {
            rows.emplace_back();
            pen = 0;
            gap = 0;
        }
        // A word too long for a whole row is cut at the last character that
        // fits and the remainder starts the next row.
        while (measure(word, token.size) > width) {
            std::string head = word;
            while (!head.empty() && measure(head, token.size) > width)
                popCodepoint(head);
            if (head.empty()) break;
            place(head, pen);
            word.erase(0, head.size());
            rows.emplace_back();
            pen = 0;
            gap = 0;
        }
        if (word.empty()) continue;
        place(word, pen + gap);
        pen += gap + measure(word, token.size);
    }
    if (rowAfterPicture && rows.size() > 1) rows.pop_back();
    return rows;
}

/// How far a click on a speaker's name may move and still be a click.
constexpr double kChatNameClickSlack = 8.0;

/// The slant a synthetic italic gets. There is one face in this build --
/// Ubuntu Bold; italic is not shipped at all -- so <i> is drawn the way a
/// browser draws a missing italic: by shearing the upright glyphs.
constexpr double kItalicShear = 0.21; // ~12 degrees

/// One run of chat text.
///
/// Outlined like every other label, at gardn's size * kTextStrokeRatio. The
/// fill is drawn on its own so a translucent span (a suggestion row's
/// description) does not also thin its outline, which stays opaque. Every
/// transcript run is opaque.
/// Render a styled run of chat text.
/// Time O(bytes + pixels), space O(bytes + pixels).
void chatRun(Canvas& canvas, const std::string& s, double x, double baseline, double size,
             std::uint32_t fill, double alpha, bool italic = false, bool underline = false) {
    if (italic) {
        // Sheared about the baseline, so the run keeps its origin and the row
        // below is not walked into.
        canvas.save();
        canvas.translate(static_cast<float>(x), static_cast<float>(baseline));
        canvas.transform(1.0f, 0.0f, static_cast<float>(-kItalicShear), 1.0f, 0.0f, 0.0f);
        canvas.translate(static_cast<float>(-x), static_cast<float>(-baseline));
    }

    TextStyle style;
    style.size = size;
    style.baseline = Baseline::Alphabetic;
    style.fill = kInk;
    style.stroke = kInk;

    if (alpha >= 1.0) {
        style.fill = fill;
        text(canvas, s, x, baseline, style);
    } else {
        text(canvas, s, x, baseline, style);
        style.strokeWidth = 0;
        style.fill = fill;
        canvas.setGlobalAlpha(static_cast<float>(alpha));
        text(canvas, s, x, baseline, style);
        canvas.setGlobalAlpha(1.0f);
    }

    if (underline) {
        // A hairline a tenth of the point size below the baseline, outlined
        // like the glyphs so it stays readable over the world behind it.
        const double width = measure(s, size);
        const double y = baseline + size * 0.1;
        canvas.beginPath();
        canvas.moveTo(static_cast<float>(x), static_cast<float>(y));
        canvas.lineTo(static_cast<float>(x + width), static_cast<float>(y));
        canvas.setLineWidth(static_cast<float>(std::max(1.0, size * 0.07) + size * kTextStrokeRatio));
        setStroke(canvas, kInk);
        canvas.stroke();
        canvas.setLineWidth(static_cast<float>(std::max(1.0, size * 0.07)));
        setStroke(canvas, fill, alpha);
        canvas.stroke();
    }

    if (italic) canvas.restore();
}

/// A word as it is drawn. "&nbsp;" arrives as U+00A0 so that the split on
/// spaces does not break there; once the word is whole it is a space again,
/// which is the glyph every face has.
/// Replace nonbreaking spaces for display.
/// Time O(bytes), space O(bytes).
std::string withSpaces(std::string word) {
    for (std::size_t at = word.find(kNoBreakSpace); at != std::string::npos;
         at = word.find(kNoBreakSpace, at + 1)) {
        word.replace(at, 2, " ");
    }
    return word;
}

/// One transcript line as runs: the channel's tag and the sender, then the
/// body's own markup.
///
/// A player's line reads "[Squad] name: text" -- the tag and the name in the
/// channel's colour (a Local sender in grey), the text white -- except an
/// admin's announcement, which is all in the Admin colour. A channel's
/// notice, which has no sender, is the text alone in the channel's colour.
/// The server's own lines carry no tag at all, and a colour their markup
/// names always wins over the channel's.
///
/// `fetchImages` off draws every picture as the word "[image]" without asking
/// for it: the format bar's preview runs on a draft, and a URL being typed
/// one character at a time is a fetch per keystroke of a link that is not one
/// yet.
/// Split the chat line into tokens.
/// Time O(bytes^3 + T), space O(bytes^2 + S) (amortized).
std::vector<ChatToken> chatLineTokens(const ChatLine& line, bool fetchImages = true,
                                      bool* dynamic = nullptr) {
    std::vector<ChatToken> tokens;
    const int tab = chatTabOf(line.channel);
    std::uint32_t bodyFill = kPaper;
    // Add a word to the current line.
    // Callback time O(bytes), space O(bytes) (amortized).
    const auto word = [&](const std::string& text, std::uint32_t fill, bool joins = false) {
        ChatToken token;
        token.text = text;
        token.size = kChatTextSize;
        token.fill = fill;
        token.joinsPrevious = joins;
        tokens.push_back(std::move(token));
    };
    // The colon belongs to the body's colour, and hangs off the name.
    // Build a signature for the chat line.
    // Callback time O(bytes^2), space O(bytes).
    const auto signature = [&](const std::string& name, std::uint32_t fill) {
        std::size_t at = 0;
        while (at < name.size()) {
            const std::size_t space = name.find(' ', at);
            const std::string part =
                name.substr(at, space == std::string::npos ? std::string::npos : space - at);
            if (!part.empty()) {
                word(part, fill);
                tokens.back().author = tab >= 0;
            }
            if (space == std::string::npos) break;
            at = space + 1;
        }
        word(":", bodyFill, true);
    };

    if (tab >= 0) {
        const ChatTabStyle& style = kChatTabStyles[tab];
        // An announcement is in its tab's colour throughout, text included.
        if (line.author.empty() || tab == kTabAdmin) bodyFill = style.colour;
        if (!line.author.empty()) {
            word(std::string("[") + style.label + "]", style.colour);
            if (line.channel == net::ChatChannel::WhisperSent) word("To", style.colour);
            signature(line.author, tab == kTabLocal ? kChatAuthorGrey : style.colour);
        }
    } else if (!line.author.empty() && line.author != "System") {
        // A named voice of the server's own, such as the skin studio's.
        signature(line.author, kChatAuthorGrey);
    }

    // The wire carries markup, not plain text: every boss announcement is a
    // <b style="color: ..."> and every multi-line command answer is joined
    // with <br/>. Splitting the raw string on spaces printed the tags as
    // words; parseMarkup turns them back into styling.
    bool afterWhitespace = true;
    for (const MarkupSpan& span : parseMarkup(line.text)) {
        if (dynamic && (span.blink || !span.image.empty())) *dynamic = true;
        if (span.lineBreak) {
            ChatToken token{{}, kChatTextSize, kPaper, false, false, false, true, false};
            token.code = span.code;
            token.pre = span.preformatted;
            tokens.push_back(std::move(token));
            afterWhitespace = true;
            continue;
        }
        const std::uint32_t fill = span.hasColor ? span.color : bodyFill;

        if (!span.image.empty()) {
            // Only a picture that has loaded is a block: its size is what the
            // row is made of. Until then -- and for good on a build that
            // cannot fetch one -- a word says what is there.
            const RemoteImage picture = fetchImages ? remoteImage(span.image) : RemoteImage{};
            ChatToken token;
            token.size = kChatTextSize;
            if (fetchImages && picture.state == RemoteImage::State::Ready) {
                token.image = span.image;
                token.imageWidth = picture.width;
                token.imageHeight = picture.height;
            } else {
                token.text = picture.state == RemoteImage::State::Loading  ? "[loading image]"
                             : picture.state == RemoteImage::State::Failed ? "[image failed to load]"
                                                                           : "[image]";
                token.fill = kChatAuthorGrey;
                token.italic = true;
            }
            tokens.push_back(std::move(token));
            afterWhitespace = true;
            continue;
        }

        if (span.preformatted) {
            // A <pre> keeps its spaces: each word carries the run of spaces
            // after it, and nothing is inserted between them. A row can still
            // break between two of them -- the column is narrower than a pre
            // is allowed to be -- but no space is lost or added.
            std::string text = span.text;
            for (std::size_t tab = text.find('\t'); tab != std::string::npos;
                 tab = text.find('\t', tab)) {
                text.replace(tab, 1, "    ");
            }
            std::size_t at = 0;
            while (at < text.size()) {
                std::size_t end = text.find(' ', at);
                if (end == std::string::npos) end = text.size();
                end = text.find_first_not_of(' ', end);
                if (end == std::string::npos) end = text.size();
                ChatToken token{withSpaces(text.substr(at, end - at)),
                                kChatTextSize,
                                fill,
                                span.italic,
                                span.underline,
                                span.blink,
                                false,
                                true};
                token.code = span.code;
                token.pre = true;
                tokens.push_back(std::move(token));
                at = end;
            }
            afterWhitespace = true;
            continue;
        }
        std::size_t at = 0;
        while (at < span.text.size()) {
            const std::size_t space = span.text.find_first_of(" \t\r\n", at);
            const std::string text =
                span.text.substr(at, space == std::string::npos ? std::string::npos : space - at);
            if (!text.empty()) {
                ChatToken token{withSpaces(text), kChatTextSize, fill,  span.italic,
                                span.underline,   span.blink,    false, !afterWhitespace};
                token.code = span.code;
                tokens.push_back(std::move(token));
                afterWhitespace = false;
            }
            if (space == std::string::npos) break;
            afterWhitespace = true;
            at = space + 1;
        }
        // A span ending mid-word ("<b>Hel</b>lo") must not gain a space at
        // the style change; one ending on a space must keep it.
        if (!span.text.empty()) {
            const char last = span.text.back();
            afterWhitespace = last == ' ' || last == '\t' || last == '\r' || last == '\n';
        }
    }
    return tokens;
}

/// One laid-out row of a message, its last baseline at `rowBaseline`: a
/// picture, or the <code>/<pre> plates and then the runs over them. Shared by
/// the transcript and the format bar's preview.
/// Render a row of chat.
/// Time O(items * iterations + T), space O(S) (including chatRun()).
void drawChatRow(Canvas& canvas, const ChatRow& row, Rect column, double rowBaseline, double time) {
    const double above = ascent(kChatTextSize);
    const double below = -descent(kChatTextSize);
    const double cellBottom = rowBaseline + below;
    if (!row.image.empty()) {
        drawRemoteImage(canvas, row.image, column.x, cellBottom - kChatImageMargin - row.imageHeight,
                        row.imageWidth, row.imageHeight);
        return;
    }

    // The plates first, under every run. A <pre>'s spans the column and abuts
    // the next row's, so a block reads as one slab; a <code>'s hugs its runs.
    if (row.pre) {
        setFill(canvas, kInk, kChatCodeAlpha);
        canvas.fillRect(
            static_cast<float>(column.x - kChatCodePad), static_cast<float>(cellBottom - row.height),
            static_cast<float>(column.w + kChatCodePad * 2), static_cast<float>(row.height));
    } else {
        for (std::size_t first = 0; first < row.runs.size();) {
            std::size_t last = first;
            const int code = row.runs[first].code;
            while (code != 0 && last + 1 < row.runs.size() && row.runs[last + 1].code == code) {
                ++last;
            }
            if (code != 0) {
                const double left = column.x + row.runs[first].x - kChatCodePad;
                const double right = column.x + row.runs[last].x + row.runs[last].width + kChatCodePad;
                canvas.beginPath();
                canvas.roundRect(
                    static_cast<float>(left), static_cast<float>(rowBaseline - above - 1.0),
                    static_cast<float>(right - left), static_cast<float>(above + below + 2.0),
                    static_cast<float>(kChatCodeRadius));
                setFill(canvas, kInk, kChatCodeAlpha);
                canvas.fill();
            }
            first = last + 1;
        }
    }

    for (const ChatPlacedRun& run : row.runs) {
        // `blink 1s step-start infinite`, which is what the reference's
        // <blink> resolves to: shown for the first half of every second and
        // hidden for the second.
        if (run.blink && std::fmod(time, 1.0) >= 0.5) continue;
        chatRun(canvas, run.text, column.x + run.x, rowBaseline, run.size, run.fill, 1.0, run.italic,
                run.underline);
    }
}

/// The three flag families `/forcelocalplayerflags` can set, by the names the
/// reference's own enums give them -- src/player.ts is what an operator has
/// been typing at, so the same words have to work here.
struct NamedFlag {
    const char* name;
    std::uint32_t value;
};
constexpr NamedFlag kFaceFlagNames[] = {
    {"Poisoned", FacePoisoned},           {"Dandelioned", FaceDandelioned},
    {"DeadEyes", FaceDeadEyes},           {"SquareEyes", FaceSquareEyes},
    {"Attacking", FaceAttacking},         {"Defending", FaceDefending},
    {"HasCorruption", FaceHasCorruption}, {"Undead", FaceUndead},
};
constexpr NamedFlag kEquipFlagNames[] = {
    {"Cutter", EquipCutter},     {"ThirdEye", EquipThirdEye}, {"Observer", EquipObserver},
    {"Antennae", EquipAntennae}, {"Test1", EquipTest1},       {"Crown", EquipCrown},
    {"Disc", EquipDisc},         {"Bandage", EquipBandage},
};
constexpr NamedFlag kRenderFlagNames[] = {
    {"Glitch", PlayerRenderGlitch},
};

// List the names of the active flags.
// Time O(flags * bytes), space O(bytes).
template <std::size_t N>
std::string flagNameList(const NamedFlag (&flags)[N]) {
    std::string out;
    for (const NamedFlag& flag : flags) {
        if (!out.empty()) out += ", ";
        out += flag.name;
    }
    return out;
}

/// Folds a run of flag names into one mask. A bare NUMBER anywhere in the run
/// takes over outright, which is how the reference reads it: it is an escape
/// hatch for a bit the table does not name yet.
/// Combine the named flags into a bitmask.
/// Time O(n^3), space O(bytes).
template <std::size_t N>
bool foldFlags(const NamedFlag (&table)[N], const std::vector<std::string>& names, std::uint32_t& out,
               std::string& unknownOut) {
    out = 0;
    for (const std::string& name : names) {
        const NamedFlag* found = nullptr;
        const std::string wanted = lowerCase(name);
        for (const NamedFlag& flag : table) {
            if (lowerCase(flag.name) == wanted) found = &flag;
        }
        if (found != nullptr) {
            out |= found->value;
            continue;
        }
        bool numeric = !name.empty();
        for (const char c : name) {
            if (!std::isdigit(static_cast<unsigned char>(c))) numeric = false;
        }
        if (!numeric) {
            unknownOut = name;
            return false;
        }
        out = static_cast<std::uint32_t>(std::strtoul(name.c_str(), nullptr, 10));
        return true;
    }
    return true;
}

} // namespace

// The newest lines usually stay in the same slots for many frames. Compare
// the actual layout inputs since deletes and backlogs can change the list
// without advancing the new-message counter.
struct App::ChatTranscript {
    struct Message {
        ChatLine line;
        Rect textColumn;
        std::uint64_t deleteId = 0;
        std::vector<ChatRow> rows;
        double height = 0;
        bool dynamic = true;
    };
    std::vector<Message> newestFirst;
    std::unique_ptr<Canvas> layer;
    std::uint64_t revision = 0;
    std::uint64_t painted = 0;
    double bottom = 0;
};

// Check whether the player pressed the chat box.
// Time O(buttons), space O(1).
bool App::pressedChatBox() const {
    // The slot says "Press Enter to chat...", and on a phone there is no Enter
    // to press. Clicking an input to focus it is what every other field in the
    // client already does -- and what the reference's chat, which is a real
    // DOM input, does by being one.
    //
    // Against the box the LAST frame painted, like everything else that
    // hit-tests the chat: this runs before the draw pass, and the slot does not
    // move between the two.
    if (chatOpen_ || chatBox_.w <= 0) return false;
    const Vec2 pointer{window_.mouseX(), window_.mouseY()};
    // A panel over the slot owns the press. The tall lists start at x = 100
    // and the slot at 115, so they really do overlap -- and the two panels
    // that hide the chat entirely leave the box behind them.
    if (menus_.capturesMouse(pointer)) return false;
    return window_.mousePressed(MouseButton::Left) && chatBox_.contains(pointer);
}

// Scroll through the chat history.
// Time O(buttons), space O(1).
bool App::scrollChat() {
    // A finger dragging the transcript, which is a phone's only way back
    // through it. Tested against where the finger LANDED, as every list's drag
    // is, and never claims the wheel: a finger has none to give the zoom.
    const TouchPan& pan = window_.touchPan();
    const bool suggestingNow = chatOpen_ && chatSuggestion_ >= 0;
    if (pan.active && menus_.settings().showChat && chatColumn_.w > 0 && !suggestingNow) {
        const Vec2 origin{pan.originX, pan.originY};
        if (chatColumn_.contains(origin) && !menus_.capturesMouse(origin)) {
            // Dragging DOWN pulls older lines into view, and older is further
            // off the bottom, which is what the offset counts. The draw clamps
            // the ceiling, as it does for the wheel.
            chatScroll_ = std::max(0.0, chatScroll_ + pan.dy);
        }
    }

    // Hovering the chat is not scrolling it: a frame with no wheel in it is
    // nobody's, and claiming those would stop the zoom working for a pointer
    // that happens to be resting in the corner.
    if (window_.wheelDelta() == 0) return false;
    // A box that is not on screen answers for nothing over it: chatColumn_ is
    // where the chat LAST painted, and switching it off in settings leaves
    // that rectangle behind.
    if (!menus_.settings().showChat) return false;
    // Against the box the LAST frame painted, like everything else that
    // hit-tests the chat.
    if (chatColumn_.w <= 0) return false;
    const Vec2 pointer{window_.mouseX(), window_.mouseY()};
    if (!chatColumn_.contains(pointer)) return false;
    // A panel over the column owns the wheel; the tall lists really do overlap
    // the chat's corner.
    if (menus_.capturesMouse(pointer)) return false;
    // The command list is a picker the arrow keys move through, not a
    // transcript -- but it is drawn in this column, and a wheel over it must
    // still not reach the zoom behind it.
    const bool suggesting = chatOpen_ && chatSuggestion_ >= 0;
    if (!suggesting) {
        // Positive is a scroll up, which shows OLDER lines -- and older is
        // further off the bottom, which is what the offset counts. The ceiling
        // needs the transcript's height, so the draw applies it.
        chatScroll_ = std::max(0.0, chatScroll_ + window_.wheelDelta() * kChatWheelStep);
    }
    return true;
}

// Check for the chat command shortcut.
// Time O(1), space O(1).
bool App::chatSlashPressed() const {
    return window_.keyPressed(Key::Slash);
}

// Open chat with a slash ready for a command.
// Time O(1), space O(1).
void App::openChatWithSlash() {
    chatOpen_ = true;
    chatDraft_ = "/";
    chatField_.focusAtEnd(chatDraft_, timeSeconds_);
    // Open the command list at once, exactly as typing a `/` into an
    // already-open line does (see editChatLine, which only re-selects the
    // top row when the draft CHANGES -- and the draft does not change on
    // the frames after this one, so the list would otherwise stay hidden).
    chatSuggestion_ = 0;
}

// Open the chat on the Whisper tab, addressed to one player.
// Time O(bytes), space O(bytes).
void App::openWhisperTo(const std::string& name) {
    net_.setWhisperPartner(name);
    chatSendTab_ = kTabWhisper;
    chatOpen_ = true;
    // A command half typed is not something to say to a friend.
    if (!chatDraft_.empty() && chatDraft_[0] == '/') chatDraft_.clear();
    chatField_.focusAtEnd(chatDraft_, timeSeconds_);
    chatSuggestion_ = -1;
    chatHistoryAt_ = -1;
}

// Open the profile of the player whose name in the chat was clicked.
// Time O(names + bytes), space O(bytes).
void App::clickChatName() {
    // On release, and only where the press landed: a drag from a name is
    // selecting text. The chat need not be open -- a press on a line of it is
    // never an attack (sendInputFrame).
    const Vec2 pointer{window_.mouseX(), window_.mouseY()};
    if (window_.mousePressed(MouseButton::Left)) {
        chatNamePressed_.clear();
        if (!afk_view::capturesMouse(pointer.x, pointer.y) && !menus_.capturesMouse(pointer) && !contextMenu_.contains(pointer) &&
            !tutorial_.capturesMouse(pointer)) {
            for (const ChatNameHit& hit : chatNameHits_) {
                if (!hit.bounds.contains(pointer)) continue;
                chatNamePressed_ = hit.name;
                chatNamePressedAt_ = pointer;
                break;
            }
        }
    }
    if (!window_.mouseReleased(MouseButton::Left) || chatNamePressed_.empty()) return;
    const std::string name = std::move(chatNamePressed_);
    chatNamePressed_.clear();
    if (distance(pointer, chatNamePressedAt_) > kChatNameClickSlack || !net_.haveSession()) return;
    net_.sendChat("/profile " + name);
    // As sending the command by hand does; the draft is kept.
    chatOpen_ = false;
    chatSuggestion_ = -1;
    chatHistoryAt_ = -1;
}

// Edit the current chat message.
// Time O(n + T), space O(bytes + S) (amortized).
void App::editChatLine() {
    if (!chatTabSendable(chatSendTab_, net_.isSkinAdmin())) chatSendTab_ = kTabLocal;
    const std::string before = chatDraft_;
    ui::TextEditOptions typing;
    // What the channel puts in front of the line counts against the server's
    // cap too, and a whisper's can be long enough to push the end of a full
    // draft off it -- cut mid-character, as the server cuts by the byte.
    const std::size_t overhead = chatChannelCommand(chatSendTab_, net_.whisperPartner()).size();
    typing.maxBytes =
        std::min(kChatDraftBytes, kServerChatBytes - std::min(kServerChatBytes, overhead));
    // Up/Down are never the caret's on this one-line field: the open command
    // list takes them for its rows, as the reference's keydown handler
    // preventDefaults them, and with it closed they walk the sent lines.
    typing.upDown = false;
    ui::editText(window_, chatDraft_, chatField_, timeSeconds_, typing);
    bool recalled = false;
    if (chatSuggestion_ < 0 && !chatHistory_.empty()) {
        // keyTyped, so a held arrow keeps stepping, as it does in a shell.
        const bool up = window_.keyTyped(Key::Up), down = window_.keyTyped(Key::Down);
        const int last = static_cast<int>(chatHistory_.size()) - 1;
        if (up && !down) {
            if (chatHistoryAt_ < 0) {
                chatHistoryDraft_ = chatDraft_;
                chatHistoryAt_ = last;
            } else if (chatHistoryAt_ > 0) {
                --chatHistoryAt_;
            }
            chatDraft_ = chatHistory_[static_cast<std::size_t>(chatHistoryAt_)];
            recalled = true;
        } else if (down && !up && chatHistoryAt_ >= 0) {
            if (chatHistoryAt_ < last) {
                ++chatHistoryAt_;
                chatDraft_ = chatHistory_[static_cast<std::size_t>(chatHistoryAt_)];
            } else {
                chatHistoryAt_ = -1;
                chatDraft_ = chatHistoryDraft_;
            }
            recalled = true;
        }
        if (recalled) chatField_.focusAtEnd(chatDraft_, timeSeconds_);
    }
    // The format bar's presses come first: a press on it is neither one that
    // closes the line nor one that moves the caret -- the selection it is
    // about to wrap must survive.
    if (editChatFormat(typing.maxBytes)) return;
    if (window_.mousePressed(MouseButton::Left) && (net_.isSkinAdmin() || net_.isChatModerator())) {
        const Vec2 pointer{window_.mouseX(), window_.mouseY()};
        const std::uint64_t pending = chatDeletePending_;
        chatDeletePending_ = 0;
        if (!menus_.capturesMouse(pointer) && !contextMenu_.contains(pointer) &&
            !tutorial_.capturesMouse(pointer)) {
            for (const ChatDeleteButton& action : chatDeleteButtons_) {
                if (!action.bounds.contains(pointer)) continue;
                if (pending == action.messageId && timeSeconds_ < chatDeleteUntil_) {
                    net_.deleteChat(action.messageId);
                } else {
                    chatDeletePending_ = action.messageId;
                    chatDeleteUntil_ = timeSeconds_ + kChatDeleteConfirmSeconds;
                }
                return;
            }
        }
    }
    // A press anywhere outside the chat -- a panel, the world, the strip --
    // closes the line, which is what clicking away from a focused input does
    // everywhere else. The draft is KEPT: reopening with Enter picks it back
    // up rather than throwing away half a sentence.
    if (window_.mousePressed(MouseButton::Left) && chatRegion_.w > 0 &&
        !chatRegion_.contains({window_.mouseX(), window_.mouseY()})) {
        chatOpen_ = false;
        chatSuggestion_ = -1;
        chatHistoryAt_ = -1;
        return;
    }
    // The channel strip, as last painted. The checkbox end of a tab -- all of
    // it up to the label, not just the box -- shows or hides that channel;
    // the rest picks it for sending.
    if (window_.mousePressed(MouseButton::Left)) {
        const Vec2 pointer{window_.mouseX(), window_.mouseY()};
        for (int tab = 0; tab < kChatTabCount; ++tab) {
            const Rect whole = chatTabs_[static_cast<std::size_t>(tab)];
            if (whole.w <= 0 || !whole.contains(pointer)) continue;
            if (chatTabChecks_[static_cast<std::size_t>(tab)].contains(pointer)) {
                menus_.settings().chatChannels ^= static_cast<std::uint8_t>(1u << tab);
                // Back to the newest line: an offset into the old selection
                // of lines points at nothing in the new one.
                chatScroll_ = 0;
            } else if (chatTabSendable(tab, net_.isSkinAdmin())) {
                chatSendTab_ = tab;
            }
            break;
        }
    }
    // Tab and a press on the line's "[Local]" both step on to the next
    // channel, wrapping, in strip order; Shift+Tab steps back. Past the tabs
    // that cannot be sent to, so the step always lands on one that can.
    // Switch to the next available chat channel.
    // Callback time O(iterations), space O(1).
    const auto stepChannel = [&](int step) {
        do {
            chatSendTab_ = (chatSendTab_ + step + kChatTabCount) % kChatTabCount;
        } while (!chatTabSendable(chatSendTab_, net_.isSkinAdmin()));
    };
    // Against the box the last frame painted: input runs before the draw, and
    // the field does not move between the two.
    if (chatBox_.w > 0) {
        const ui::InputPrefix prefix = chatPrefix(chatSendTab_, net_.whisperPartner());
        const Rect tag = ui::inputPrefixBounds(chatBox_, ui::InputLook::Chat, &prefix);
        if (window_.mousePressed(MouseButton::Left) &&
            tag.contains({window_.mouseX(), window_.mouseY()})) {
            // The tag's press, not the field's: it must not also drop the
            // caret at the start of the line or begin a selection there.
            stepChannel(1);
        } else {
            ui::trackTextMouse(
                window_, chatField_, chatBox_,
                ui::inputFieldRun(chatBox_, chatDraft_, chatField_, ui::InputLook::Chat, &prefix),
                chatDraft_, timeSeconds_);
        }
        // The chat line is open or it is not; a press outside must not blur it
        // into a state where it takes keys but shows no caret.
        chatField_.focused = true;
    }
    // The list opens on the first '/' and re-selects its top row whenever the
    // filter changes, which is what the reference's `input` handler does.
    // Not for a line Up/Down just brought back, though: a recalled command
    // would open the list, and the next Up would go to its rows instead of
    // further back through what was sent.
    if (chatDraft_ != before) {
        chatSuggestion_ = (!recalled && !chatDraft_.empty() && chatDraft_[0] == '/') ? 0 : -1;
    }

    // A switch word is acted on as typed, ahead of the command list -- which
    // would otherwise take the Enter to complete "/squad" into "/squad ". The
    // line stays open on the new channel, ready for what is said there.
    if (window_.keyPressed(Key::Enter)) {
        const int target = chatSwitchTarget(chatDraft_);
        if (target >= 0) {
            chatSendTab_ = target;
            chatDraft_.clear();
            chatField_.focusAtEnd(chatDraft_, timeSeconds_);
            chatSuggestion_ = -1;
            return;
        }
    }

    if (chatSuggestion_ >= 0) {
        const std::vector<const ChatCommand*> matches =
            matchChatCommands(chatDraft_, net_.isSkinAdmin(), net_.isChatModerator());
        if (matches.empty()) {
            chatSuggestion_ = -1;
        } else {
            const int last = static_cast<int>(matches.size()) - 1;
            if (chatSuggestion_ > last) chatSuggestion_ = last;
            if (window_.keyPressed(Key::Down)) {
                chatSuggestion_ = std::min(chatSuggestion_ + 1, last);
            }
            if (window_.keyPressed(Key::Up)) chatSuggestion_ = std::max(chatSuggestion_ - 1, 0);
            // Completing wins over sending: with a row highlighted, Enter fills
            // the command in rather than posting a half-typed one.
            if (window_.keyPressed(Key::Tab) || window_.keyPressed(Key::Enter)) {
                const ChatCommand* chosen = matches[static_cast<std::size_t>(chatSuggestion_)];
                chatDraft_ = std::string(chosen->command) + " ";
                // Setting an <input>'s value puts its caret at the end; left
                // where it was, the next keystroke lands inside the command.
                chatField_.focusAtEnd(chatDraft_, timeSeconds_);
                chatSuggestion_ = -1;
                return;
            }
            if (window_.keyPressed(Key::Escape)) {
                chatSuggestion_ = -1;
                return;
            }
        }
    }

    // With no list up to complete into, Tab is the channel's.
    if (window_.keyPressed(Key::Tab)) stepChannel(window_.shiftHeld() ? -1 : 1);

    if (window_.keyPressed(Key::Enter)) {
        if (!chatDraft_.empty()) {
            // The same line twice in a row is kept once, as a shell does.
            if (chatHistory_.empty() || chatHistory_.back() != chatDraft_) {
                chatHistory_.push_back(chatDraft_);
                if (chatHistory_.size() > kChatHistoryLines) chatHistory_.erase(chatHistory_.begin());
            }
            sendChatLine(chatDraft_);
        }
        chatDraft_.clear();
        chatHistoryAt_ = -1;
        chatOpen_ = false;
    } else if (window_.keyPressed(Key::Escape)) {
        chatDraft_.clear();
        chatHistoryAt_ = -1;
        chatOpen_ = false;
    }
}

// Send the current chat message.
// Time O(bytes + T), space O(bytes + S).
void App::sendChatLine(const std::string& line) {
    if (line.empty()) return;
    if (!chatTabSendable(chatSendTab_, net_.isSkinAdmin())) {
        chatSendTab_ = kTabLocal;
        net_.addSystemMessage("Only full admins can send announcements. Switched to Local.");
        return;
    }
    if (handleClientCommand(line)) return;
    // "/global hi" says one line to everyone without leaving the channel, as
    // "/local hi" does on Local -- that one the server answers itself. Global
    // is a line with no slash, so the word is simply taken off.
    if (line.size() > 8 && chatSwitchTarget(line.substr(0, 7)) == kTabGlobal && line[7] == ' ') {
        const std::size_t text = line.find_first_not_of(' ', 7);
        if (text != std::string::npos) net_.sendChat(line.substr(text));
        return;
    }
    // A command is a command on every channel: "/w bob hi" typed on Squad is
    // a whisper, not a squad line reading "/w bob hi".
    if (line[0] == '/' || chatSendTab_ == kTabGlobal) {
        net_.sendChat(line);
        return;
    }
    if (chatSendTab_ == kTabWhisper && net_.whisperPartner().empty()) {
        // Nobody to answer yet. Said here rather than sent, since the server
        // has no idea who the line was meant for either.
        net_.addSystemMessage("Nobody to whisper to yet. Start with /w &lt;player&gt; "
                              "&lt;message&gt;.");
        return;
    }
    net_.sendChat(chatChannelCommand(chatSendTab_, net_.whisperPartner()) + line);
}

// Position the chat box on the title screen.
// Time O(1), space O(1).
Rect App::titleChatBox(int viewWidth, int viewHeight) {
    (void)viewWidth;
    // Bottom-left, clear of the icon column, under the transcript's left edge.
    // Fixed rather than derived, and the same slot the game draws, so both
    // read it from here.
    return {kChatFieldX, viewHeight - kChatFieldUp, kChatFieldWidth, kChatFieldHeight};
}

// Render the chat on the title screen.
// Time O(T), space O(S) (including drawChat() and drawChatField()).
void App::drawTitleChat(Canvas& canvas, double time) {
    // The whole box, transcript and all: the reference's title screen mounts
    // the same Chat the game does, and it is where the answer to a command
    // typed here lands -- as does everything said in the world while the
    // player is picking a biome. Hidden by the same switches as in the game.
    const MenuId open = menus_.open();
    const bool panelHidesChat = open == MenuId::Inventory || open == MenuId::Crafting;
    if (menus_.settings().showChat && !panelHidesChat) {
        drawChat(canvas, time);
        return;
    }
    // The slot stays either way, since Enter still opens it here. The region
    // shrinks to just the slot, so the lobby does not keep a transcript that
    // is no longer on screen as a place a press may land without closing it.
    const Rect box = titleChatBox(canvas.width(), canvas.height());
    chatRegion_ = box;
    drawChatField(canvas, box, time);
}

// Run a local chat command.
// Time O(bytes + T), space O(bytes + S) (expected, amortized).
bool App::handleClientCommand(const std::string& message) {
    // The dashboard is a panel like any other, toggled like one. Only for an
    // account the server calls an admin: anyone else's line goes to the
    // server, which answers it the way it answers any `/admin` from them.
    // The completed form ends in a space, which is why the end is trimmed.
    const std::size_t typedEnd = message.find_last_not_of(' ');
    if (typedEnd != std::string::npos && message.compare(0, typedEnd + 1, "/admin gui") == 0 &&
        net_.isSkinAdmin()) {
        menus_.toggle(MenuId::AdminDashboard);
        return true;
    }
    if (typedEnd != std::string::npos && message.compare(0, typedEnd + 1, "/admin arena gui") == 0 &&
        net_.isSkinAdmin()) {
        menus_.openAdminArena();
        return true;
    }
    if (message == "/guild-menu" || message == "/guild menu") {
        // The reference refuses this outside a running game because its panel
        // lives on the game object. This client's panel is a lobby menu too,
        // so it opens wherever the icon strip is up -- and says the
        // reference's line only where there is genuinely nothing to open.
        if (screen_ == Screen::Lobby || screen_ == Screen::Playing || screen_ == Screen::Dead) {
            menus_.toggle(MenuId::Guild);
        } else {
            net_.addSystemMessage("Guild menu is only available in-game.");
        }
        return true;
    }

    if (typedEnd != std::string::npos && message.compare(0, typedEnd + 1, "/friend-menu") == 0) {
        if (screen_ == Screen::Lobby || screen_ == Screen::Playing || screen_ == Screen::Dead) {
            menus_.toggle(MenuId::Friends);
        } else {
            net_.addSystemMessage("The friends menu is only available in-game.");
        }
        return true;
    }

    if (message.rfind("/forcelocalplayerflags", 0) != 0) return false;

    std::vector<std::string> words;
    std::string word;
    for (const char c : message.substr(std::string("/forcelocalplayerflags").size())) {
        if (c == ' ' || c == '\t') {
            if (!word.empty()) words.push_back(std::exchange(word, std::string()));
        } else {
            word.push_back(c);
        }
    }
    if (!word.empty()) words.push_back(word);

    WorldView::LocalFlagOverride& override = net_.view().localFlags;
    if (words.empty()) {
        const auto mine = net_.view().entities().find(net_.view().self().netId);
        const std::uint32_t face = mine == net_.view().entities().end() ? 0 : mine->second.faceFlags;
        const std::uint32_t equip = mine == net_.view().entities().end() ? 0 : mine->second.equipFlags;
        const std::uint32_t render =
            mine == net_.view().entities().end() ? 0 : mine->second.renderFlags;
        net_.addSystemMessage(
            "Usage: /forcelocalplayerflags &lt;face|equip|render&gt; &lt;flag1&gt; "
            "[flag2] ...<br/>Face flags: " +
            flagNameList(kFaceFlagNames) + "<br/>Equip flags: " + flagNameList(kEquipFlagNames) +
            "<br/>Render flags (skins): " + flagNameList(kRenderFlagNames) +
            "<br/>Current: faceFlags=" + std::to_string(face) +
            ", equipFlags=" + std::to_string(equip) + ", renderFlags=" + std::to_string(render));
        return true;
    }

    const std::string family = lowerCase(words.front());
    const std::vector<std::string> names(words.begin() + 1, words.end());

    std::uint32_t value = 0;
    std::string unknown;
    if (family == "face") {
        if (!foldFlags(kFaceFlagNames, names, value, unknown)) {
            net_.addSystemMessage("Unknown face flag: " + unknown);
            return true;
        }
        override.overridesFace = true;
        override.faceFlags = static_cast<std::uint8_t>(value);
        net_.addSystemMessage("Set local faceFlags to " + std::to_string(value));
    } else if (family == "equip") {
        if (!foldFlags(kEquipFlagNames, names, value, unknown)) {
            net_.addSystemMessage("Unknown equip flag: " + unknown);
            return true;
        }
        override.overridesEquip = true;
        override.equipFlags = static_cast<std::uint16_t>(value);
        net_.addSystemMessage("Set local equipFlags to " + std::to_string(value));
    } else if (family == "render") {
        if (!foldFlags(kRenderFlagNames, names, value, unknown)) {
            net_.addSystemMessage("Unknown render flag: " + unknown);
            return true;
        }
        override.overridesRender = true;
        override.renderFlags = value;
        net_.addSystemMessage("Set local renderFlags to " + std::to_string(value));
    } else {
        net_.addSystemMessage("Usage: /forcelocalplayerflags &lt;face|equip|render&gt; "
                              "&lt;flag1&gt; [flag2] ...");
    }
    return true;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

// Get the chat area.
// Time O(1), space O(1).
Rect App::chatArea() const {
    return {kChatX, window_.height() - kChatTabsUp, kChatPanelWidth, kChatTabsUp};
}

// Render the chat.
// Time O(n^2 + T), space O(bytes + S) (amortized).
void App::drawChat(Canvas& canvas, double time) {
    const double bottom = canvas.height();
    const Rect plate{kChatX, bottom - kChatPanelUp, kChatPanelWidth, kChatPanelUp - kChatPanelDown};
    const Rect field{kChatFieldX, bottom - kChatFieldUp, kChatFieldWidth, kChatFieldHeight};
    // With the format bar up, the transcript (or the command list) ends where
    // the bar begins: the bar is the bottom of the same box, drawn by
    // drawChatField with the line it formats.
    Rect panel = plate;
    if (chatOpen_ && chatFormatOpen_) panel.h = chatFormatBarLayout(field).bar.y - plate.y;
    const Rect column{panel.x + kChatTextInset, panel.y, panel.w - kChatTextInset * 2, panel.h};
    // The transcript, the strip over it while it is up, and the line under
    // it, as one box. A press outside it closes the chat, and a press inside
    // must not -- selecting a message and picking a channel are both done
    // with the box open.
    const double regionTop = chatOpen_ ? bottom - kChatTabsUp : plate.y;
    chatRegion_ = {plate.x, regionTop, plate.w, field.bottom() - regionTop};
    // For the wheel, which runs before this draw and needs last frame's box.
    chatColumn_ = plate;

    // Open, the box sits on its panel under the channel strip. Closed, the
    // lines stand over the world on their outlines alone.
    if (chatOpen_) {
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(plate.x), static_cast<float>(plate.y),
                         static_cast<float>(plate.w), static_cast<float>(plate.h),
                         static_cast<float>(kChatPanelRadius));
        setFill(canvas, kInk, kChatPlateAlpha);
        canvas.fill();
        drawChatTabs(canvas, bottom);
    }

    // A leading slash swaps the transcript for the command list -- the
    // reference hides one element and shows the other in the same slot. Up
    // exactly while it has a row to highlight, which is the state the arrow
    // keys read: Escape, a completion and a filter with no matches all put the
    // transcript back until the next keystroke, as the reference's do.
    const bool suggesting = chatOpen_ && chatSuggestion_ >= 0;
    if (suggesting) {
        const std::vector<const ChatCommand*> matches =
            matchChatCommands(chatDraft_, net_.isSkinAdmin(), net_.isChatModerator());
        if (!matches.empty()) {
            // Clamped locally: the key handler owns the selection, and a draw
            // pass that edited it would fight whatever the last keystroke did.
            const int selected = clamp(chatSuggestion_, 0, static_cast<int>(matches.size()) - 1);

            // Enough scroll to keep the highlighted row in view, which is what
            // the reference's scrollIntoView({block:'nearest'}) amounts to.
            const int visible = std::max(1, static_cast<int>(column.h / kChatSuggestionRowHeight));
            const int first = selected >= visible ? selected - visible + 1 : 0;

            canvas.save();
            canvas.beginPath();
            canvas.rect(static_cast<float>(panel.x), static_cast<float>(panel.y),
                        static_cast<float>(panel.w), static_cast<float>(panel.h));
            canvas.clip();
            double y = column.y;
            for (std::size_t i = static_cast<std::size_t>(first); i < matches.size(); ++i) {
                if (y >= column.bottom()) break;
                if (static_cast<int>(i) == selected) {
                    setFill(canvas, kPaper, 0.15);
                    canvas.fillRect(static_cast<float>(panel.x), static_cast<float>(y),
                                    static_cast<float>(panel.w),
                                    static_cast<float>(kChatSuggestionRowHeight));
                }
                const double baseline = y + 4.0 + ascent(kChatSuggestionSize);
                const double textX = column.x + 4.0;
                chatRun(canvas, matches[i]->command, textX, baseline, kChatSuggestionSize, 0xAADDFFu,
                        1.0);
                const double afterCommand =
                    textX + measure(matches[i]->command, kChatSuggestionSize) + 6.0;
                // The description is ellipsised rather than wrapped: its span
                // is `overflow: hidden; text-overflow: ellipsis; white-space:
                // nowrap`.
                const double room = column.right() - 4.0 - afterCommand;
                const std::string description =
                    ellipsize(std::string("- ") + matches[i]->description, 12.0, room);
                chatRun(canvas, description, afterCommand, baseline, 12.0, kPaper, 0.5);
                y += kChatSuggestionRowHeight;
            }
            canvas.restore();
        }
    } else {
        // The transcript is the one thing outside a panel a player can select:
        // it is static, it is prose, and it is the half of the chat box worth
        // copying out. The command list above is not -- it is a live picker
        // the arrow keys move through.
        //
        // Left-drag is also the attack control and the transcript sits in the
        // corner people aim across, so sendInputFrame drops the attack for a
        // press that landed ON a line and for the drag that follows it. Only
        // that press: the bands are tight around the glyphs, so hovering over
        // the chat still shoots.
        ui::TextCaptureScope capture(true);

        // The lines stack UP from the newest, whose last row sits just above
        // the panel's bottom; the offset the wheel builds moves the whole
        // stack down, sliding the newest out under the input.
        const double newestBaseline = panel.bottom() - kChatLastBaselineUp;
        const double oldestBaseline = panel.y + kChatFirstBaselineDown;

        // Only the channels whose boxes are ticked. The server's own lines are
        // on no tab and always pass.
        const std::uint8_t shown = menus_.settings().chatChannels;
        const bool hideSupers = !menus_.settings().showSuperMessages;
        // Check whether the current channel filter allows the message.
        // Callback time O(bytes), space O(1).
        const auto passes = [shown, hideSupers](const ChatLine& line) {
            if (hideSupers && isSuperBossLine(line)) return false;
            const int tab = chatTabOf(line.channel);
            return tab < 0 || ((shown >> tab) & 1u) != 0;
        };

        // How many lines landed since the last frame. A transcript resting at
        // the bottom simply shows them; one the reader has scrolled back
        // through has to be held still against them, below.
        const std::uint64_t arrived = net_.chatSequence() - chatSeenSeq_;
        chatSeenSeq_ = net_.chatSequence();

        // Newest first, and only as far back as the panel can show -- plus
        // whatever the wheel has scrolled past the bottom of it. Wrapping a
        // hundred-line transcript every frame to then clip all but fifteen
        // rows of it is work nobody sees.
        //
        // Walked in two goes, the second only when a new line moves the
        // offset, so the walk back is resumed rather than started again.
        const bool moderating = chatOpen_ && (net_.isSkinAdmin() || net_.isChatModerator());
        if (!chatTranscript_) chatTranscript_ = std::make_shared<ChatTranscript>();
        ChatTranscript& transcript = *chatTranscript_;
        auto& newestFirst = transcript.newestFirst;
        std::size_t count = 0;
        bool dynamic = false;
        double content = 0;        // every laid-out row, in pixels
        double arrivedContent = 0; // the part of it that just landed
        std::uint64_t walked = 0;  // lines walked past, shown or not
        auto it = net_.chat().rbegin();
        const auto oldest = net_.chat().rend();
        // Lay out the chat transcript from the bottom up.
        // Callback time O(items + T), space O(S) (amortized).
        const auto layoutBack = [&](double needed, std::uint64_t atLeast) {
            for (; it != oldest && (content < needed || walked < atLeast); ++it) {
                const bool landed = walked < arrived;
                ++walked;
                if (!passes(*it)) continue;
                const std::uint64_t deleteId = moderating ? it->messageId : 0;
                Rect textColumn = column;
                if (deleteId != 0) textColumn.w -= kChatDeleteWidth + kChatTextInset * 2;
                if (count == newestFirst.size()) newestFirst.emplace_back();
                auto& message = newestFirst[count++];
                if (message.dynamic || message.textColumn.w != textColumn.w ||
                    message.line.channel != it->channel || message.line.author != it->author ||
                    message.line.text != it->text) {
                    message.line = *it;
                    message.dynamic = !Fonts::ready();
                    message.rows = layoutChatMessage(chatLineTokens(*it, true, &message.dynamic),
                                                     textColumn.w);
                    message.height = messageHeight(message.rows);
                    ++transcript.revision;
                }
                message.deleteId = deleteId;
                message.textColumn = textColumn;
                dynamic |= message.dynamic;
                content += message.height;
                if (landed) arrivedContent += message.height;
            }
        };
        // The lines that arrived are laid out whether or not they are in view:
        // their height is what the offset has to move by.
        const double span = newestBaseline - oldestBaseline;
        layoutBack(span + kChatLineHeight * 2 + chatScroll_, chatScroll_ > 0 ? arrived : 0);

        // A line landing while the reader is parked up the transcript must not
        // drag what they are reading out from under them. It lands at the
        // BOTTOM, so everything above it moves up by its height -- and the
        // offset is counted off that bottom, so growing it by the same amount
        // leaves the view exactly where it was.
        if (chatScroll_ > 0 && arrivedContent > 0) {
            chatScroll_ += arrivedContent;
            layoutBack(span + kChatLineHeight * 2 + chatScroll_, 0);
        }

        // The oldest line is as far back as the wheel goes. Only a walk that
        // reached it knows the whole height, so the ceiling is applied here
        // rather than where the wheel is read; a clamp can only ever LOWER the
        // offset, so there is nothing left to lay out afterwards.
        const double slack = content - kChatLineHeight - span;
        if (it == oldest) chatScroll_ = clamp(chatScroll_, 0.0, slack > 0 ? slack : 0.0);
        // A transcript with more than it can show is one a finger can drag --
        // see scrollChat. One that fits keeps its press immediate, so a finger
        // aimed across the corner still swings.
        if (slack > 0 || chatScroll_ > 0) ui::TouchScrollRegions::instance().record(panel);

        if (count != newestFirst.size() || bottom != transcript.bottom) {
            newestFirst.resize(count);
            transcript.bottom = bottom;
            ++transcript.revision;
        }
        if (!newestFirst.empty()) {
            const double above = ascent(kChatTextSize);
            const double below = -descent(kChatTextSize);
            const Vec2 pointer{window_.mouseX(), window_.mouseY()};
            LayerBox box;
            LayerStart layer = LayerStart::Off;
#ifdef __EMSCRIPTEN__
            // One blit for the resting transcript. Keep live draws for
            // interactions, loading images, blinking text and resize drags.
            if (!dynamic && !chatOpen_ && chatScroll_ == 0 && !panel.contains(pointer) &&
                cacheDensity_ == window_.uiScale()) {
                layer = beginKeptLayer(canvas, transcript.layer, panel, box, transcript.revision,
                                       transcript.painted);
            }
#endif
            Canvas& target = layer == LayerStart::Paint ? *transcript.layer : canvas;
            if (layer == LayerStart::Keep) {
                blitLayer(canvas, *transcript.layer, box, 1.0);
            } else {
                target.save();
                target.beginPath();
                target.rect(static_cast<float>(panel.x), static_cast<float>(panel.y),
                            static_cast<float>(panel.w), static_cast<float>(panel.h));
                target.clip();
            }
            // The baseline of the message's LAST row; its others stack above.
            double baseline = newestBaseline + chatScroll_;
            for (const auto& message : newestFirst) {
                const auto& rows = message.rows;
                const double firstRow = baseline - (message.height - rows.front().height);
                // One button beside the author, including for wrapped text and images.
                if (message.deleteId != 0) {
                    const double top = firstRow + below - rows.front().height;
                    const Rect action{column.right() - kChatDeleteWidth,
                                      top + (kChatLineHeight - kChatDeleteHeight) * 0.5,
                                      kChatDeleteWidth, kChatDeleteHeight};
                    if (action.y >= panel.y && action.bottom() <= panel.bottom()) {
                        const bool hover = action.contains(pointer);
                        const bool confirm = message.deleteId == chatDeletePending_;
                        if (hover || confirm) {
                            setFill(canvas, kDanger, 0.22);
                            canvas.fillRect(static_cast<float>(panel.x), static_cast<float>(top),
                                            static_cast<float>(panel.w),
                                            static_cast<float>(baseline + below - top));
                        }
                        ui::button(canvas, action, confirm ? "Confirm" : "Delete", hover,
                                   hover && window_.mouseDown(MouseButton::Left),
                                   ButtonStyle{kDanger, 2.0, 3.0, 11.0});
                        if (hover) window_.setCursorShape(CursorShape::Hand);
                        chatDeleteButtons_.push_back({action, message.deleteId});
                    }
                }
                double rowBaseline = firstRow;
                for (std::size_t index = 0; index < rows.size(); ++index) {
                    const ChatRow& row = rows[index];
                    if (index > 0) rowBaseline += row.height;
                    // A row's cell runs from just under its own glyphs up to
                    // just under the previous row's.
                    const double cellBottom = rowBaseline + below;
                    const double cellTop = cellBottom - std::max(row.height, above + below);
                    if (cellBottom < panel.y || cellTop > panel.bottom()) continue;
                    if (layer != LayerStart::Keep)
                        drawChatRow(target, row, message.textColumn, rowBaseline, time);
                    // The speaker's name is a link to their profile.
                    for (const ChatPlacedRun& run : row.runs) {
                        // A cached row still participates in selection and hit testing.
                        if (layer == LayerStart::Keep)
                            TextSelect::instance().record(run.text, message.textColumn.x + run.x,
                                                          rowBaseline, run.size);
                        if (!run.author) continue;
                        const double top = std::max(cellTop, panel.y);
                        const Rect name{message.textColumn.x + run.x, top, run.width,
                                        std::min(cellBottom, panel.bottom()) - top};
                        if (name.h <= 0) continue;
                        chatNameHits_.push_back({name, message.line.author});
                        if (!name.contains(pointer) || menus_.capturesMouse(pointer)) continue;
                        setFill(canvas, run.fill);
                        canvas.fillRect(static_cast<float>(name.x), static_cast<float>(rowBaseline + 2.0),
                                        static_cast<float>(name.w), 1.5f);
                        window_.setCursorShape(CursorShape::Hand);
                    }
                }
                baseline = firstRow - rows.front().height;
                if (baseline + below < panel.y) break;
            }
            if (layer != LayerStart::Keep) target.restore();
            if (layer == LayerStart::Paint) endLayer(canvas, target, box, 1.0);
        }
    }

    drawChatField(canvas, field, time);
}

// Render the chat channel tabs.
// Time O(bytes + pixels), space O(bytes + pixels).
void App::drawChatTabs(Canvas& canvas, double bottom) {
    static_assert(kChatTabCount == 6, "App::chatTabs_ holds one rect per tab");
    // The labels are controls, not page text: a press on one picks a channel
    // and must not start a selection.
    ui::TextCaptureScope off(false);
    const std::uint8_t shown = menus_.settings().chatChannels;
    const Vec2 pointer{window_.mouseX(), window_.mouseY()};
    double x = kChatX;
    const double y = bottom - kChatTabsUp;
    for (int tab = 0; tab < kChatTabCount; ++tab) {
        const ChatTabStyle& style = kChatTabStyles[tab];
        const double width =
            kChatTabLabelX + measure(style.label, kChatTabLabelSize) + kChatTabPadRight;
        const Rect whole{x, y, width, kChatTabHeight};

        canvas.beginPath();
        canvas.roundRect(static_cast<float>(whole.x), static_cast<float>(whole.y),
                         static_cast<float>(whole.w), static_cast<float>(whole.h),
                         static_cast<float>(kChatTabRadius));
        setFill(canvas, kInk, kChatPlateAlpha);
        canvas.fill();

        const Rect box{x + kChatCheckInset, y + (kChatTabHeight - kChatCheckSize) * 0.5, kChatCheckSize,
                       kChatCheckSize};
        setFill(canvas, kChatCheckFrame);
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(box.x), static_cast<float>(box.y),
                         static_cast<float>(box.w), static_cast<float>(box.h), 1.5f);
        canvas.fill();
        if (((shown >> tab) & 1u) != 0) {
            setFill(canvas, kChatCheckFill);
            canvas.fillRect(static_cast<float>(box.x + kChatCheckEdge),
                            static_cast<float>(box.y + kChatCheckEdge),
                            static_cast<float>(box.w - kChatCheckEdge * 2),
                            static_cast<float>(box.h - kChatCheckEdge * 2));
        }

        TextStyle label;
        label.size = kChatTabLabelSize;
        label.fill = style.colour;
        label.baseline = Baseline::Alphabetic;
        text(canvas, style.label, x + kChatTabLabelX, y + kChatTabBaselineDown, label);

        chatTabs_[static_cast<std::size_t>(tab)] = whole;
        chatTabChecks_[static_cast<std::size_t>(tab)] = {x, y, kChatTabLabelX - 2.0, kChatTabHeight};
        if (whole.contains(pointer)) window_.setCursorShape(CursorShape::Hand);
        x += width + kChatTabGap;
    }
}

// Render the chat input.
// Time O(T), space O(S) (including chatPrefix() and inputField()).
void App::drawChatField(Canvas& canvas, Rect box, double time) {
    chatBox_ = box;
    // Open, the line is white on a black edge with the channel it sends to at
    // its head. Closed, it is the browser build's dark see-through slot, so it
    // does not sit over the game as a white box. inputField records the box
    // for the on-screen keyboard either way, which a closed line needs: the
    // tap that raises the keyboard is the one that opens it.
    if (chatOpen_) {
        const ui::InputPrefix prefix = chatPrefix(chatSendTab_, net_.whisperPartner());
        ui::inputField(canvas, box, chatDraft_, {}, true, time, &chatField_, false, ui::InputLook::Chat,
                       &prefix);
        // The tag is a button: it steps the line on to the next channel.
        if (ui::inputPrefixBounds(box, ui::InputLook::Chat, &prefix)
                .contains({window_.mouseX(), window_.mouseY()})) {
            window_.setCursorShape(CursorShape::Hand);
        }
        drawChatFormat(canvas, box, time);
    } else {
        // The card belongs to the open line: closing the chat, by any of the
        // paths that do, puts it away too.
        chatFormatOpen_ = false;
        chatFormatToggle_ = {};
        chatFormatPanel_ = {};
        ui::inputField(canvas, box, chatDraft_, "Press Enter to chat...", false, time, &chatField_,
                       false, ui::InputLook::Overlay);
    }
}

// Check whether the formatting toolbar has the pointer.
// Time O(1), space O(1).
bool App::chatFormatCaptures(Vec2 point) const {
    if (chatFormatToggle_.w > 0 && chatFormatToggle_.contains(point)) return true;
    return chatFormatOpen_ && chatFormatPanel_.w > 0 && chatFormatPanel_.contains(point);
}

// Apply formatting to the chat input.
// Time O(items * bytes + bytes^2), space O(bytes).
bool App::editChatFormat(std::size_t maxBytes) {
    // Apply the pending change.
    // Callback time O(items * bytes + bytes^2), space O(bytes).
    const auto apply = [&](ChatFormat format, std::uint32_t colour) {
        if (applyChatFormat(chatDraft_, chatField_.selection, format, colour, maxBytes)) {
            // An edit like any other: the caret shows solid, and the line is
            // no longer the history entry it may have been recalled from.
            chatField_.caretSeconds = timeSeconds_;
            chatHistoryAt_ = -1;
        }
        chatField_.focused = true;
    };

    // The word processor's three, which need no bar up. editText skips typed
    // characters under Ctrl, so the letter does not also land.
    if (window_.ctrlHeld()) {
        if (window_.keyPressed(Key::B)) apply(ChatFormat::Bold, 0);
        if (window_.keyPressed(Key::I)) apply(ChatFormat::Italic, 0);
        if (window_.keyPressed(Key::U)) apply(ChatFormat::Underline, 0);
    }

    // Escape takes the bar down before it reaches the line, which it would
    // close and empty. The command list keeps its own first claim on it.
    if (chatFormatOpen_ && chatSuggestion_ < 0 && window_.keyPressed(Key::Escape)) {
        chatFormatOpen_ = false;
        return true;
    }

    if (!window_.mousePressed(MouseButton::Left)) return false;
    const Vec2 pointer{window_.mouseX(), window_.mouseY()};
    // Against the rects the last frame painted, like the rest of the chat.
    if (chatFormatToggle_.w > 0 && chatFormatToggle_.contains(pointer)) {
        chatFormatOpen_ = !chatFormatOpen_;
        return true;
    }
    if (!chatFormatCaptures(pointer)) return false;
    for (std::size_t i = 0; i < kChatFormatChipCount; ++i) {
        if (chatFormatChips_[i].contains(pointer)) {
            apply(kChatFormatChipActions[i], 0);
            return true;
        }
    }
    for (std::size_t i = 0; i < kChatFormatColourCount; ++i) {
        if (chatFormatSwatches_[i].contains(pointer)) {
            apply(ChatFormat::Colour, kChatFormatColours[i]);
            return true;
        }
    }
    // The rest of the bar is the bar's: a press between its buttons must not
    // drop the selection they are about to wrap.
    return true;
}

// Render the chat formatting toolbar.
// Time O(bytes + T), space O(bytes + S).
void App::drawChatFormat(Canvas& canvas, Rect field, double time) {
    // Controls, not page text: a press on one must not start a selection.
    ui::TextCaptureScope off(false);
    const ChatFormatBarLayout layout = chatFormatBarLayout(field);
    const Vec2 pointer{window_.mouseX(), window_.mouseY()};
    // Get the hover.
    // Callback time O(1), space O(1).
    const auto hover = [&](Rect r) {
        const bool over = r.contains(pointer);
        if (over) window_.setCursorShape(CursorShape::Hand);
        return over;
    };
    // A tap on the bar must not drop a phone's keyboard: to the page it is
    // part of the field the keyboard is up for (TextFieldRegions).
    ui::TextFieldRegions& regions = ui::TextFieldRegions::instance();

    chatFormatToggle_ = layout.toggle;
    regions.record(layout.toggle);
    chatFormatButton(canvas, layout.toggle, chatFormatOpen_ || hover(layout.toggle));
    {
        const double size = 14.0;
        const double baseline =
            layout.toggle.y + layout.toggle.h * 0.5 + (ascent(size) + descent(size)) * 0.5;
        chatRun(canvas, "Aa", layout.toggle.x + (layout.toggle.w - measure("Aa", size)) * 0.5, baseline,
                size, kPaper, 1.0);
    }

    if (!chatFormatOpen_) {
        chatFormatPanel_ = {};
        return;
    }
    chatFormatPanel_ = layout.bar;
    chatFormatChips_ = layout.chips;
    chatFormatSwatches_ = layout.swatches;
    regions.record(layout.bar);

    // A band a shade darker than the transcript's plate it sits on, so the
    // bar reads as the bottom of the same box rather than as more lines. On
    // the title screen with the transcript switched off, it is the band alone.
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(layout.bar.x), static_cast<float>(layout.bar.y),
                     static_cast<float>(layout.bar.w), static_cast<float>(layout.bar.h),
                     static_cast<float>(kChatPanelRadius));
    setFill(canvas, kInk, kChatPlateAlpha);
    canvas.fill();

    // The draft as the transcript will draw it. One row: a draft that wraps
    // shows its last, which is where the caret usually is.
    const Rect& preview = layout.preview;
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(preview.x), static_cast<float>(preview.y),
                     static_cast<float>(preview.w), static_cast<float>(preview.h),
                     static_cast<float>(kChatFormatButtonRadius));
    setFill(canvas, kInk, kChatFormatPreviewAlpha);
    canvas.fill();
    const Rect column{preview.x + kChatTextInset, preview.y, preview.w - kChatTextInset * 2, preview.h};
    const double baseline =
        preview.y + preview.h * 0.5 + (ascent(kChatTextSize) + descent(kChatTextSize)) * 0.5;
    if (chatDraft_.empty()) {
        chatRun(canvas,
                ellipsize("Format text or add images from " + chatImageHostSummary(), 12.0, column.w),
                column.x, baseline, 12.0, kChatFormatHintGrey, 1.0, true);
    } else {
        ChatLine line;
        line.channel = net::ChatChannel::System;
        line.text = chatDraft_;
        const std::vector<ChatRow> rows = layoutChatMessage(chatLineTokens(line, false), column.w);
        if (!rows.empty()) {
            canvas.save();
            canvas.beginPath();
            canvas.rect(static_cast<float>(preview.x), static_cast<float>(preview.y),
                        static_cast<float>(preview.w), static_cast<float>(preview.h));
            canvas.clip();
            drawChatRow(canvas, rows.back(), column, baseline, time);
            canvas.restore();
        }
    }

    for (std::size_t i = 0; i < kChatFormatChipCount; ++i) {
        const Rect& r = layout.chips[i];
        chatFormatButton(canvas, r, hover(r));
        // B, I and U are drawn in the style they apply, as a word processor's
        // toolbar draws them -- the face is bold already, so B is just bigger.
        const ChatFormat action = kChatFormatChipActions[i];
        const double size = action == ChatFormat::Bold ? 16.0 : kChatFormatLabelSize;
        const char* label = kChatFormatChipLabels[i];
        const double y = r.y + r.h * 0.5 + (ascent(size) + descent(size)) * 0.5;
        chatRun(canvas, label, r.x + (r.w - measure(label, size)) * 0.5, y, size, kPaper, 1.0,
                action == ChatFormat::Italic, action == ChatFormat::Underline);
    }
    for (std::size_t i = 0; i < kChatFormatColourCount; ++i) {
        const Rect& r = layout.swatches[i];
        const std::uint32_t colour = kChatFormatColours[i];
        inlaid(canvas, r, colour, 2.0, 3.0, 1.0, hover(r) ? lighten(colour, 0.2) : colour);
    }
}

// Render the console logs.
// Time O(n^2 + T), space O(lines + bytes + S) (including textWidth() and textAtAlpha()).
void App::drawConsoleLogs(Canvas& canvas, bool inGame) {
    if (!menus_.settings().showConsoleLogs) return;
    const std::vector<ConsoleLine> lines = consoleLines();
    if (lines.empty()) return;

    // The left column between the HUD's flower block and the chat box, which
    // is the one stretch of that side nothing else is drawn in. Off the game
    // there is no chat to clear, only the same block's height to start under.
    constexpr double kTop = 170.0;
    constexpr double kLineHeight = 16.0;
    constexpr double kTextSize = 12.0;
    constexpr double kMaxWidth = 600.0;
    const double bottom = canvas.height() - (inGame ? kChatPanelUp : 0.0) - 8.0;
    const int room = static_cast<int>((bottom - kTop) / kLineHeight);
    if (room <= 0) return;
    const double maxWidth = std::min(kMaxWidth, canvas.width() * 0.4);

    const auto now = std::chrono::steady_clock::now();
    // Newest at the bottom; the oldest still alive go when there is no room.
    std::vector<const ConsoleLine*> shown;
    for (auto it = lines.rbegin(); it != lines.rend() && static_cast<int>(shown.size()) < room; ++it) {
        const double age = std::chrono::duration<double>(now - it->at).count();
        if (age < kConsoleLineSeconds) shown.push_back(&*it);
    }

    TextStyle style;
    style.size = kTextSize;
    style.baseline = Baseline::Bottom;
    double y = bottom;
    for (const ConsoleLine* line : shown) {
        const double age = std::chrono::duration<double>(now - line->at).count();
        // Full strength for the first 70% of its life, then fading out.
        const double fadeStart = kConsoleLineSeconds * 0.7;
        const double alpha =
            age > fadeStart ? 1.0 - (age - fadeStart) / (kConsoleLineSeconds - fadeStart) : 1.0;
        switch (line->level) {
            case LogLevel::Info:
                style.fill = 0xFFFFFFu;
                break;
            case LogLevel::Warning:
                style.fill = 0xFFDD57u;
                break;
            case LogLevel::Error:
                style.fill = 0xFF4444u;
                break;
        }
        std::string shownText = line->text;
        if (textWidth(canvas, shownText, kTextSize) > maxWidth) {
            while (!shownText.empty() && textWidth(canvas, shownText + "...", kTextSize) > maxWidth) {
                shownText.pop_back();
            }
            shownText += "...";
        }
        textAtAlpha(canvas, shownText, 8.0, y, style, clamp(alpha, 0.0, 1.0));
        y -= kLineHeight;
    }
}

} // namespace flix
