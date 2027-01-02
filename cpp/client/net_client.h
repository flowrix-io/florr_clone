#pragma once
// NetClient handles the socket and handshake. The net_*.cpp handlers
// turn messages into the profile, world view and other state the UI reads.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "client/chat_bubbles.h"
#include "client/boost_view.h"
#include "client/inventory.h"
#include "client/world_view.h"
#include "shared/game/absorb.h"
#include "shared/game/checkpoints.h"
#include "shared/game/config.h"
#include "shared/game/skin_format.h"
#include "shared/game/skills.h"
#include "shared/game/terrain.h"
#include "shared/game/trials.h"
#include "shared/game/waves.h"
#include "shared/net/admin_dashboard.h"
#include "shared/net/admin_db.h"
#include "shared/net/protocol.h"
#include "shared/net/transport.h"

namespace flix {

class WorldMaps;
class MapData;

/// The account state the server sends after login, and keeps up to date.
struct Profile {
    /// The server's count of the Profile or ProfileDelta last applied, which
    /// ProfileCheck reports back so the server knows which state it is judging.
    std::uint32_t revision = 0;
    std::string username;
    /// The server made this account and named it, and its owner may still
    /// pick a name of their own -- once (net::kAccountGuest).
    bool guest = false;
    /// False while the owner has never chosen a password, so the session
    /// token is the only way into the account and a password change asks for
    /// no current one (net::kAccountNoPassword).
    bool hasPassword = true;
    /// The owner keeps this account's card from other players' `/profile`
    /// (net::kAccountProfileHidden).
    bool profileHidden = false;
    /// The owner lets other players' `/profile` show the account's saved
    /// loadouts (net::kAccountProfileShowsBuilds). Off until chosen.
    bool profileShowsBuilds = false;
    double totalXp = 0;
    int level = 1;
    double stars = 0; ///< see PlayerProgress::stars
    /// Balance for rolls at the Bounty Keeper.
    double killCoins = 0;

    using Stack = Inventory::Stack;
    Inventory inventory;

    struct Slot {
        std::uint16_t petalIndex = 0xFFFF;
        Rarity rarity = Rarity::Common;
        // Check whether the slot is empty.
        // Time O(1), space O(1).
        bool empty() const { return petalIndex == 0xFFFF; }
    };
    std::vector<Slot> loadout;

    /// The snapshot can change the live form without editing the saved bar.
    SelfState::TerminalForms terminalForms{};

    std::uint16_t livePetalIndex(const ContentRegistry& registry, int slot, std::uint16_t item) const {
        if (slot < 0 || slot >= kLoadoutActiveSlots) return item;
        const auto form = terminalForms[slot];
        return form && *form < registry.petalCount() && registry.petal(item).mechanics.randomForm
                   ? *form
                   : item;
    }

    /// Bar slot `slot` as it is actually equipped -- a mimic resolved to the
    /// petal it copies, by the server's own rule (resolveEquippedPetal).
    /// Get the equipped.
    /// Time O(items * bytes), space O(bytes).
    EquippedPetal equipped(const ContentRegistry& registry, int slot) const {
        // Look up the petal equipped in this slot.
        // Callback time O(1), space O(1).
        return resolveEquippedPetal(registry, slot, [&](int i) {
            if (i < 0 || static_cast<std::size_t>(i) >= loadout.size()) return EquippedPetal{};
            const Slot& at = loadout[static_cast<std::size_t>(i)];
            if (at.empty()) return EquippedPetal{};
            return EquippedPetal{livePetalIndex(registry, i, at.petalIndex), at.rarity, at.rarity};
        });
    }

    SkillSet skills;

    /// Milliseconds the account still had to wait for its next oracle craft
    /// when this profile was sent; 0 when it may craft now. A duration, not a
    /// deadline: NetClient turns it into one on its own clock as it arrives.
    std::uint32_t oracleCooldownMillis = 0;
    /// The same for the account's next trade at a trader.
    std::uint32_t traderCooldownMillis = 0;
    AbsorbUsage absorbUsage;
    double absorbResetAtMillis = 0; ///< On renderClockMillis().
    /// Kills per mob and tier, flattened as `mobIndex * kRarityCount + tier`.
    /// A dense grid rather than a map: the gallery reads every cell of it once
    /// per frame, and there are only a few hundred.
    std::vector<std::uint32_t> mobKills;

    /// The saved loadouts, by preset number (loadoutPresetName), each in
    /// `loadout`'s shape. Empty for a preset never saved.
    std::array<std::vector<Slot>, kLoadoutPresetCount> presets;

    // Get the kill count.
    // Time O(1), space O(1).
    std::uint32_t killCount(std::uint16_t mobIndex, Rarity rarity) const {
        const std::size_t at = static_cast<std::size_t>(mobIndex) * kRarityCount + rarityIndex(rarity);
        return at < mobKills.size() ? mobKills[at] : 0;
    }

    /// Unspent talent points. Derived from the level exactly as the server
    /// derives it, so the panel never shows a balance the server would refuse.
    /// Get the talent points.
    /// Time O(tiers), space O(1).
    int talentPoints() const { return availableTalentPoints(level, skills); }

    /// How many of one petal at one tier the account holds.
    /// Get the stack count.
    /// Time O(1), space O(1).
    std::uint32_t stackCount(std::uint16_t petalIndex, Rarity rarity) const {
        return inventory.count(petalIndex, rarity);
    }
};

/// Another account's public card, as `/profile <name>` answers it
/// (net::ServerMessage::PlayerProfileView). Only what the server keeps for an
/// account: there is no time-played or best-score ledger to show.
struct PlayerProfileView {
    std::string name;
    bool online = false;
    /// The account is muted: only ever true for a moderator or an admin.
    bool muted = false;
    /// How long ago the account was last on, as of this answer; 0 while it is
    /// online or when the server never recorded one.
    double lastSeenAgoMillis = 0;
    std::string joined; ///< "YYYY-MM-DD" (UTC), empty when unknown
    double totalXp = 0;
    int level = 1;
    double stars = 0;
    double mobsKilled = 0;
    int streak = 0;
    int mazeLevel = 0; ///< 0 when the maze was never entered
    std::string guild; ///< the guild's tag, empty for none
    std::vector<Profile::Slot> loadout;
    std::vector<Profile::Stack> inventory; ///< rarest first
    /// The account's mob gallery, Profile::mobKills's shape: kills per mob
    /// and tier, flattened as `mobIndex * kRarityCount + tier`.
    std::vector<std::uint32_t> mobKills;
    /// The saved loadouts, by preset (loadoutPresetName), in preset order --
    /// empty unless the owner lets the card show them.
    std::vector<std::pair<int, std::vector<Profile::Slot>>> builds;

    // Get the kill count.
    // Time O(1), space O(1).
    std::uint32_t killCount(std::uint16_t mobIndex, Rarity rarity) const {
        const std::size_t at = static_cast<std::size_t>(mobIndex) * kRarityCount + rarityIndex(rarity);
        return at < mobKills.size() ? mobKills[at] : 0;
    }
};

/// One row of the Achievements panel, in kAchievements' order
/// (net::ServerMessage::Achievements).
struct AchievementState {
    /// The goal's figure, capped at the achievement's target.
    double progress = 0;
    bool claimed = false;
    /// The account wears this achievement's name style.
    bool styleWorn = false;
};

/// One row of the account leaderboard.
struct LeaderboardRow {
    std::string name;
    int level = 1;
    double totalXp = 0;
};

/// This week's board (net::ServerMessage::WeeklyBoard): the top Apex killers
/// and damage dealers, best first, and how long until it resets.
struct WeeklyBoardState {
    struct Row {
        std::string name;
        double value = 0;
    };
    std::vector<Row> apexKills;
    std::vector<Row> damage;
    /// Until the next Friday 12:00 AM US Central, as of the answer's arrival.
    double resetInMillis = 0;
    /// Counts answers, so the panel knows when to restart its countdown.
    std::uint32_t serial = 0;
    bool received = false;
};

/// Damage credited toward loot for one boss (net::MobDamageBoard).
struct MobDamageShare {
    std::uint32_t mobNetId = 0;
    /// Thousandths of max HP, personal for Universal events and pooled otherwise.
    int permille = 0;
    /// This flower currently qualifies for loot.
    bool eligible = false;
};

/// This flower's share of every boss it is fighting (net::MobDamageBoard).
/// `receivedAtMillis` is on renderClockMillis(); the shares drop themselves
/// when the server has gone quiet for a while, which covers a death or a lag
/// spike.
struct MobDamageBoardState {
    double receivedAtMillis = 0.0;
    std::vector<MobDamageShare> shares;

    // Find the matching entry in the mob damage board state.
    // Time O(mobs), space O(1).
    const MobDamageShare* find(std::uint32_t netId) const {
        for (const MobDamageShare& share : shares) {
            if (share.mobNetId == netId) return &share;
        }
        return nullptr;
    }
};

/// One entry of the global notification feed.
struct NotificationEntry {
    /// The server's own id string. It is what the read set is keyed on, so it
    /// travels verbatim rather than being re-derived from the timestamp.
    std::string id;
    net::NotificationKind kind = net::NotificationKind::Generic;
    /// What the notice is about, which its row draws as the icon: a petal
    /// index for a craft, a mob index for a universal spawn, kInvalidIndex
    /// for anything else.
    std::uint16_t subject = kInvalidIndex;
    std::string message;
    /// Unix milliseconds, so "3 days ago" can be measured against a wall clock
    /// rather than against this process's uptime.
    double timestampMillis = 0;
};

/// The player's guild, as the last GuildUpdate described it.
///
/// `joined` false is the browser's `guildUpdate null`: the panel's no-guild
/// view, not merely "not fetched yet".
struct GuildState {
    struct Member {
        std::string name;
        bool online = false;
        /// The biome an online member's body is in, as the spawn picker labels
        /// it. Empty for anyone offline or without a body just now.
        std::string location;
        /// True for an officer. The leader is named by GuildState::leader.
        bool officer = false;
    };

    bool joined = false;
    /// The five-character key, shown in brackets.
    std::string tag;
    /// The free-text name the card is headed with. Never empty: the server
    /// sends the tag for a guild that has none.
    std::string name;
    std::string description;
    std::string leader;
    std::vector<Member> members;

    // Get the number of onlines.
    // Time O(members), space O(1).
    std::size_t onlineCount() const {
        std::size_t count = 0;
        for (const Member& member : members)
            count += member.online ? 1 : 0;
        return count;
    }
};

/// The player's squad, as the last SquadUpdate described it.
///
/// `inSquad` false is the browser's `squadUpdate null`. The wire ids are what
/// the minimap and the party HUD find the members' bodies by; a member with no
/// body just now -- sitting on the title screen, or looking at a death card --
/// carries a zero, and both surfaces simply skip them.
struct SquadState {
    struct Member {
        std::string account; ///< the account name, or a bot's nameplate
        std::string name;    ///< what the flower is labelled
        std::uint32_t netId = 0;
        bool leader = false;
        bool bot = false;
    };

    bool inSquad = false;
    std::string id;
    bool isPublic = false;
    std::vector<Member> members;

    /// True when `netId` belongs to a squadmate. Linear over at most four
    /// entries, which is cheaper than the set that would replace it.
    /// Check whether the squad state contains the requested value.
    /// Time O(members), space O(1).
    bool contains(std::uint32_t netId) const {
        if (!inSquad || netId == 0) return false;
        for (const Member& member : members) {
            if (member.netId == netId) return true;
        }
        return false;
    }
};

/// This account's checkpoints in the endless realm the flower stands in
/// (net::Checkpoints), for the dropdown under the minimap.
struct CheckpointState {
    struct Entry {
        Vec2 position;
        /// GeneratedSection::key of the area it stands in.
        std::uint64_t section = 0;
        std::string name;
        int difficulty = 0;
    };
    /// An answer has arrived since the last reset().
    bool known = false;
    std::vector<Entry> entries;
    /// When the next teleport is allowed, on renderClockMillis().
    double readyAtMillis = 0.0;
    /// The last refusal, empty after a request that went through.
    std::string reason;
    /// Bumped by every answer, so the dropdown can tell a teleport landed.
    std::uint32_t revision = 0;

    // Reset the checkpoint state.
    // Time O(1), space O(1).
    void reset() { *this = CheckpointState{}; }
};

/// The Infinite's discovered areas (shared/game/discovery.h), as far as the
/// fullscreen map has asked: every key the server has sent, which only ever
/// grows, and the last zone rectangle it answered for.
struct DiscoveredAreasState {
    /// An answer has arrived since the last reset().
    bool known = false;
    /// The last answer's zone rectangle, inclusive; empty when x1 < x0.
    int x0 = 0, y0 = 0, x1 = -1, y1 = -1;
    /// Areas discovered in the whole realm, as of the last answer.
    std::uint32_t total = 0;
    std::unordered_set<std::uint64_t> keys;
    /// Bumped by every answer.
    std::uint32_t revision = 0;

    // Check whether the requested range is covered.
    // Time O(1), space O(1).
    bool covers(int zx0, int zy0, int zx1, int zy1) const {
        return known && x1 >= x0 && zx0 >= x0 && zy0 >= y0 && zx1 <= x1 && zy1 <= y1;
    }
    // Reset the discovered areas state.
    // Time O(1), space O(1).
    void reset() { *this = DiscoveredAreasState{}; }
};

/// A squad invitation waiting on an answer, for the Join / Ignore card under
/// the HUD.
struct SquadInvite {
    bool waiting = false;
    /// The account that sent it, as "Invited by:" names it.
    std::string fromUsername;
    /// When it lapses, on wallClockMillis(): the server forgets an invite
    /// after kSquadInviteMillis, so the card is taken down when it does.
    std::int64_t expiresAtMillis = 0;
};

/// A guild invitation waiting on an answer.
struct GuildInvite {
    bool waiting = false;
    /// The tag, which is what an accept is matched against server-side.
    std::string guildName;
    std::string fromUsername;
    /// The free-text name, for the invite card to head itself with.
    std::string displayName;
    /// Raised when an invite lands, so the menu system can force the panel
    /// open once and then clear it. Separate from `waiting`, which stays set
    /// for as long as the invite is unanswered.
    bool justArrived = false;
};

/// The player's friends, whoever is asking to be one, and whom they blocked,
/// as the last FriendsUpdate described them.
struct FriendsState {
    struct Entry {
        std::string name;
        bool online = false;
        bool starred = false;
        /// The name style they wear (shared/game/name_styles.h).
        std::uint8_t nameStyle = 0;
        /// What their flower looks like: a skin's id, or empty, and the
        /// EquipFlags of the petals on their bar.
        std::string skinId;
        std::uint16_t equipFlags = 0;
        /// The biome an online friend is in, empty on the title screen.
        std::string location;
    };
    std::vector<Entry> friends;
    std::vector<Entry> requests;
    std::vector<Entry> blocked;
};

/// The outcome of the last craft, for the crafting panel's result animation.
struct CraftOutcome {
    bool pending = false; ///< a result arrived that the panel has not read
    bool success = false;
    std::uint16_t petalIndex = 0;
    Rarity rarity = Rarity::Common;
    /// How many upgrades the whole staged pool produced. The panel's result
    /// caption counts these, so a staged x3 that landed twice reads "x2".
    int crafted = 0;
    /// The sub-batch tail the pool could not spend, 0-4. The ring keeps this
    /// many slots filled when nothing was crafted.
    int petalsReturned = 0;
    std::string reason;
};

/// The outcome of the last oracle craft, for the oracle panel's pulse.
///
/// Its own record rather than a CraftOutcome: the two panels share the craft
/// key and the card, and a result either could read would land in whichever
/// one happened to be showing when it arrived.
struct OracleOutcome {
    bool pending = false; ///< a result arrived that the panel has not read
    bool success = false;
    std::uint16_t petalIndex = 0;
    /// The tier MADE on a success; the tier offered on a refusal.
    Rarity rarity = Rarity::Common;
    /// How many upgrades were bought -- always all of them, or none.
    int crafted = 0;
    /// How many petals went in.
    std::uint32_t spent = 0;
    std::string reason;
};

/// The outcome of the last forge at a titan. Its own record for
/// OracleOutcome's reason.
struct TitanForgeOutcome {
    bool pending = false; ///< a result arrived that the panel has not read
    bool success = false;
    /// The petal forged -- one universal of it -- or offered on a refusal.
    std::uint16_t petalIndex = 0;
    std::string reason;
};

/// The outcome of the last Assemble, for the assemble panel's landing. Its
/// own record for OracleOutcome's reason.
struct AssembleOutcome {
    bool pending = false; ///< a result arrived that the panel has not read
    bool success = false;
    /// What was asked: the assembler's tier and the recipe's place in its list.
    Rarity rarity = Rarity::Common;
    std::uint8_t recipe = 0;
    /// How many were made -- all that were asked for, or 0 on a refusal.
    std::uint16_t made = 0;
    std::string reason;
};

/// The outcome of the last Absorb, for the absorb side of the craft window:
/// its staged ring bursts on a success and is handed back on a refusal. Its
/// own record for OracleOutcome's reason.
struct AbsorbOutcome {
    bool pending = false; ///< a result arrived that the panel has not read
    bool success = false;
    double xpGained = 0;
    std::uint32_t absorbed = 0; ///< petals destroyed; 0 on a refusal
    std::string reason;
};

/// The outcome of the last trade, for the trade panel's landing. Its own
/// record for OracleOutcome's reason.
struct TradeOutcome {
    bool pending = false; ///< a result arrived that the panel has not read
    bool success = false;
    /// The petal offered, and its tier -- which is also the coin's tier.
    std::uint16_t petalIndex = 0;
    Rarity rarity = Rarity::Common;
    /// What came back for it; kNoPetal on a refusal.
    std::uint16_t receivedIndex = kNoPetal;
    std::string reason;
};

/// The shop's own reply channel: what came back from a purchase or a code.
///
/// Separate from the notice stream because the reference answers both in a
/// modal on the shop card -- "Purchase failed: ..." / "Code redemption failed:
/// ..." -- and a chat line is not that.
struct ShopOutcome {
    bool pending = false;
    bool redeem = false; ///< false for a purchase
    bool ok = false;
    double stars = 0; ///< what a redeemed code paid
    std::string message;
};

/// Held until the Bounty Keeper's panel can show the result.
struct KillCoinOutcome {
    bool pending = false;
    bool ok = false;
    std::string message;
    std::uint16_t petalIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
};

/// The Account panel's change-password reply, read the way ShopOutcome is:
/// the answer belongs on the form that asked, and a chat line is not that.
struct PasswordOutcome {
    bool pending = false; ///< a result arrived that the panel has not read
    bool ok = false;
    std::string message;
};

/// The Account panel's set-username reply, read the way PasswordOutcome is.
struct UsernameOutcome {
    bool pending = false; ///< a result arrived that the panel has not read
    bool ok = false;
    std::string message;
};

/// The answer to a sign-in the Account panel sent while this client was
/// already signed in, read the way PasswordOutcome is. A refusal leaves the
/// session as it was, on both sides -- so it has nowhere to go but the form
/// that asked; a success has already swapped the account by the time the
/// panel reads it.
struct SwitchOutcome {
    bool pending = false;
    bool ok = false;
    std::string message;
};

/// One row of the database editor's account list.
struct AdminDbAccountRow {
    std::string username;
    std::uint16_t level = 0;
    std::uint8_t flags = 0; ///< net::AdminDbAccountFlags
    /// What a search by value found it by ("37", or "Mythic Rose 37, Level 80"
    /// for several counts); empty for a name.
    std::string note;
};

/// One of the database's editable top-level tables.
struct AdminDbTableRow {
    std::string name;
    bool isArray = false;
    std::uint32_t entries = 0;
};

/// What the admin database editor knows: the account list it last asked for,
/// the tables, the ONE document it has open, and how the last edit went.
///
/// Kept here rather than in the panel because the answers arrive whether or
/// not the panel is drawing, and because `/admin db` has to open the panel
/// from a chat line. The server sends none of it to anyone the database does
/// not flag as an admin, so for everybody else this stays empty.
struct AdminDbState {
    /// Raised by the server's answer to `/admin db`. The menu system opens the
    /// panel once and clears it, as a guild invitation does.
    bool openRequested = false;
    /// The account `/admin db <name>` named. The panel opens it and clears it.
    std::string openUsername;

    /// The query the rows below answer, and how many accounts matched it --
    /// more than `accounts` holds until every page has been asked for.
    std::string listSearch;
    std::uint32_t listTotal = 0;
    std::vector<AdminDbAccountRow> accounts;
    bool listPending = false;
    /// Why the server could not read `listSearch`; empty when it could.
    std::string listError;

    std::vector<AdminDbTableRow> tables;

    /// The open document. `root` is meaningful once `loaded`.
    bool documentOpen = false;
    net::AdminDbScope scope = net::AdminDbScope::Account;
    std::string key;
    std::uint8_t flags = 0;
    bool loaded = false;
    net::AdminDbNode root;
    /// Paths asked for and not answered yet, so their rows can say so.
    std::vector<net::AdminDbPath> fetching;
    /// Moves every time a Node lands in `root`, so the text view can tell
    /// that what it was built from has been replaced.
    std::uint32_t nodeSeq = 0;

    /// The last edit's or action's answer. `resultSeq` moves on every one, so
    /// the panel can tell a new answer from the one it is already showing.
    bool resultOk = true;
    std::string resultMessage;
    std::uint32_t resultSeq = 0;
    /// Moves when a document was deleted, so the list can be asked again.
    std::uint32_t goneSeq = 0;
};

/// What the admin dashboard knows: the page of players it last asked for, the
/// bag of the one player it is looking at, whose flower this client is
/// steering, and how the last control request went.
///
/// Kept here rather than in the panel because the answers arrive whether or
/// not the panel is drawing -- the control state above all, which the server
/// pushes whenever control starts or ends, and which the strip's Release chip,
/// the hidden loadout bar and the shop all read with the panel shut. The
/// server sends none of it to anyone its admin console would not answer, so
/// for everybody else this stays empty.
struct AdminDashboardState {
    /// Moves every time the rest of this is wiped -- the socket dropping, the
    /// account being forgotten, a sign-in as another account on this socket
    /// -- and is kept across the wipe, as AdminAnnouncement::sequence is.
    /// Every connection id held here belonged to the connection, or the
    /// account, that just went, and a panel that kept its pick across it would
    /// go on naming a player by an id the next server process may well have
    /// dealt to somebody else. The panel compares this with what it last saw
    /// and lets go of its pick when it moves.
    std::uint32_t generation = 0;

    /// The query the rows below answer, and how many flowers matched it --
    /// more than `players` holds until every page has been asked for.
    std::string playersSearch;
    std::uint32_t playersTotal = 0;
    std::vector<net::AdminDashboardPlayer> players;
    bool playersPending = false;
    /// The last page asked for was refused for coming too fast (see
    /// AdminDashboardReply::Refused); cleared by the next request.
    bool playersRefused = false;

    /// The bag being shown: whose, by connection; their account name, once a
    /// page has named it; how many stacks it holds; and the pages so far.
    net::ConnectionId bagOf = 0;
    std::string bagUsername;
    std::uint32_t bagTotal = 0;
    std::vector<net::AdminDashboardStack> bag;
    bool bagPending = false;
    /// The server said that connection holds no account any more -- or not
    /// the account it was asked about, which is the same thing to the panel.
    bool bagGone = false;
    /// As playersRefused, for the bag's last page.
    bool bagRefused = false;

    /// Whose flower this client is steering, as the server last said.
    /// `active` false is its own.
    struct Control {
        bool active = false;
        net::ConnectionId connection = 0;
        std::string username;
    };
    Control control;

    /// The last Control or Release answer. `resultSeq` moves on every one, so
    /// the panel can tell a new answer from the one it is already showing.
    bool resultOk = true;
    std::string resultMessage;
    std::uint32_t resultSeq = 0;
};

/// The last announcement an admin made, as it arrived live on the Admin
/// channel. The line itself is in the transcript too, under the Admin tab;
/// this is what the HUD raises its banner from.
struct AdminAnnouncement {
    /// Who made it: the line's author, which the server signs with the
    /// sender's account name.
    std::string author;
    /// The text with its markup flattened, as a bubble's is.
    std::string text;
    /// Moves on every announcement and never goes back -- forgetting the
    /// account clears the words but not this -- so the HUD, which remembers
    /// the last one it showed and times the banner on its own clock, can
    /// always tell a new one from it. 0 is none yet.
    std::uint32_t sequence = 0;
};

struct ChatLine {
    net::ChatChannel channel = net::ChatChannel::Global;
    std::string author;
    std::string text;
    /// The flower that said it, or 0 for anything the server said in its own
    /// voice. What the bubble over a speaker's head is anchored to.
    std::uint32_t speakerNetId = 0;
    /// When the line was said, in Unix milliseconds -- a backlog line's is the
    /// server's, from before this client connected. The transcript no longer
    /// prints it.
    std::int64_t wallClockMillis = 0;
    /// Same for every recipient and on replay. Zero means no delete action.
    std::uint64_t messageId = 0;
};

/// Whether a line is the server's "A Super X has spawned" or "A Super X has
/// been defeated" announcement (GameServer::announceBosses and its defeat
/// counterpart), which the "Show Super Spawn/Kill Messages" setting hides.
/// Only the System channel: nobody can type a line onto it.
/// Check for a super boss line.
/// Time O(bytes), space O(1).
inline bool isSuperBossLine(const ChatLine& line) {
    if (line.channel != net::ChatChannel::System) return false;
    const std::string& text = line.text;
    if (text.find(">A Super ") == std::string::npos) return false;
    return text.find(" has spawned") != std::string::npos ||
           text.find(" has been defeated") != std::string::npos;
}

/// The daily-login streak, as the server computed it at authentication. The
/// title screen's streak card is the only reader; it counts down to the two
/// timestamps, which are Unix millis and so are comparable with the wall clock
/// rather than with the app's own uptime.
struct DailyStreak {
    /// False until an authentication has answered. The card does not paint
    /// before then, because "Day 0" is not a thing it can say.
    bool known = false;
    int streak = 0;
    /// True when this login is the one that claimed today. Latched for the
    /// session, exactly as the browser build latches it, so the card keeps its
    /// brighter star until the next login.
    bool newDay = false;
    int starsAwarded = 0;
    std::int64_t nextClaimAtMillis = 0;
    std::int64_t streakExpiresAtMillis = 0;
    /// The petal this login's claim granted, by petals.json id; empty when it
    /// granted none, which is every login but the one that claimed today.
    std::string petalId;
    Rarity petalRarity = Rarity::Common;
};

class NetClient : public net::TransportHandler {
  public:
    enum class Status {
        Offline,
        Connecting,
        /// Socket up, waiting for the server to accept our protocol version.
        Handshaking,
        /// Protocol accepted; may log in.
        Ready,
        LoggedIn,
        Playing,
        Failed,
    };

    // Initialize the network client.
    // Time O(1), space O(1).
    NetClient();
    // Release resources held by the network client.
    // Time O(1), space O(1).
    ~NetClient() override;

    // Connect to the game server.
    // Time O(n), space O(bytes).
    bool connect(const std::string& host, std::uint16_t port);
    // Disconnect from the game server.
    // Time O(n), space O(1).
    void disconnect();
    /// Dials the server connect() was last pointed at, again. The handshake
    /// that follows counts as a reconnection, so the app resumes the session
    /// token this client is still holding.
    /// Build the redial.
    /// Time O(n), space O(bytes).
    void redial();

    /// True while a dropped socket is waiting to be redialled.
    ///
    /// A server restart is what this exists for: the process goes away, every
    /// socket closes, and a client that did nothing about it would sit on a
    /// dead connection until somebody refreshed the page. The redial is the
    /// browser socket's own -- one second, times 1.5 per failure, capped at
    /// ten, reset the moment a handshake lands.
    /// Check whether the client is reconnecting.
    /// Time O(1), space O(1).
    bool reconnecting() const {
        // Both halves of the wait: the pause between attempts, and an attempt
        // in flight. After the first handshake there is no other reason to be
        // dialling, so a Connecting status IS a reconnection -- and without
        // this the banner's line would blink out for the length of every try.
        return retryAtMillis_ > 0 || (status_ == Status::Connecting && handshakes_ > 0);
    }

    /// Set once for every handshake AFTER the first: the socket came back.
    ///
    /// Cleared by whoever reads it, like `authAnswered`. Putting the SESSION
    /// back together is not something the socket can do for itself -- the
    /// account has to be resumed and the screen has to be steered somewhere
    /// that makes sense, and only the app knows where it was.
    bool reconnected = false;

    /// Set when the server refused the handshake: this build is not the one it
    /// is serving. Cleared by whoever reads it. See client/web/reload.h for
    /// what the browser does about it.
    bool staleBuild = false;

    /// After a refused handshake: this build is NEWER than the server's, which
    /// has installed an update and not yet restarted onto it. Redials every
    /// few seconds until it has, instead of leaving the refusal up for good.
    /// Wait for the for server restart.
    /// Time O(1), space O(1).
    void waitForServerRestart();

    /// Services the socket. Call once per frame with a small timeout so the
    /// render loop keeps its cadence even when nothing arrives.
    /// Process pending network events.
    /// Time O(bytes + T), space O(bytes + S).
    void poll(int timeoutMillis = 0);

    /// Hands everything sent since the last poll to the socket now. poll()
    /// does this too, but only after reading, at the top of a frame -- so a
    /// request made while the frame updates waits for the NEXT one.
    /// Flush the pending data.
    /// Time O(bytes + frames), space O(bytes).
    void flush() { dialer_.flush(); }

    /// The transport underneath, for reading: its state and its socket's byte
    /// counts. The test harness pairs these with the server's end to tell
    /// whether anything is on its way to either side.
    /// Get the dialer.
    /// Time O(1), space O(1).
    const net::Dialer& dialer() const { return dialer_; }

    // Get the status.
    // Time O(1), space O(1).
    Status status() const { return status_; }
    /// Whether this client is holding an account: logged in, or in a game.
    /// Everything the server says about an account or a world is only
    /// meaningful while this holds.
    /// Check the have session.
    /// Time O(1), space O(1).
    bool haveSession() const { return status_ == Status::LoggedIn || status_ == Status::Playing; }
    // Get last error.
    // Time O(1), space O(1).
    const std::string& lastError() const { return lastError_; }

    // -- requests ----------------------------------------------------------
    // Request account registration.
    // Time O(bytes + frames), space O(bytes).
    void requestRegister(const std::string& username, const std::string& password);
    /// Asks the server for a new guest account, which it names and gives a
    /// password nobody is told. Answered like a registration: an AuthResult
    /// carrying the session token that is the account's only credential.
    /// Request guest access.
    /// Time O(bytes + frames), space O(bytes).
    void requestGuest();
    /// Picks this guest account's username, once. The answer lands in
    /// usernameOutcome(), and a success also renames profile().
    /// Request a username change.
    /// Time O(bytes + frames), space O(bytes).
    void requestSetUsername(const std::string& username);
    /// Keeps this account's card from other players' `/profile`, or shows it
    /// again. Answered with a Profile whose profileHidden is what was stored.
    /// Request a profile visibility change.
    /// Time O(bytes + frames), space O(bytes).
    void requestSetProfileHidden(bool hidden);
    /// Let (or stop letting) other players' `/profile` show this account's
    /// saved loadouts. Answered with a Profile whose profileShowsBuilds is
    /// what was stored.
    void requestSetProfileShowsBuilds(bool shown);
    // Request sign-in.
    // Time O(bytes + frames), space O(bytes).
    void requestLogin(const std::string& username, const std::string& password);
    // Resume the session.
    // Time O(bytes + frames), space O(bytes).
    void resumeSession(const std::string& token);
    /// Ends the session: tells the server to log the account out -- which
    /// revokes every token it holds and signs out its other connections --
    /// then drops every scrap of the account this client was holding. The socket stays
    /// up -- the connection is not the session -- so the status falls back to
    /// Ready and the login form can be used again without a reconnect.
    /// Sign out of the game.
    /// Time O(n), space O(bytes).
    void logout();
    /// `spawnChoice` is one of the server's spawn-picker ids -- a door on some
    /// map (`garden`, or a qualified `<map>:<door>`), or "pvp" / "maze" for
    /// the two realms that have no map -- and empty (or "default") for the
    /// beginner ground. It is NOT a biome name: the server resolves it through
    /// WorldMaps::choice(), and a door a map marks not pickable is only
    /// honoured for an admin session.
    /// `playerName` is the flower's nameplate; empty spawns as "Unnamed".
    /// `prestige` asks for the chosen door's prestige twin
    /// (shared/game/prestige.h); the server ignores it for a tree without
    /// the Prestige talent, and for the arena and the maze.
    /// Ask to enter the game.
    /// Time O(bytes + frames), space O(bytes).
    void joinGame(int viewportWidth, int viewportHeight, const std::string& spawnChoice = {},
                  const std::string& playerName = {}, bool prestige = false);
    /// True from joinGame() until the server answers it: with JoinAccepted,
    /// or with the Bad notice that is its only way of saying no. Only ever
    /// true while logged in -- a dropped socket takes the join with it, and a
    /// login that follows starts with none.
    /// Check whether the player is waiting to join.
    /// Time O(1), space O(1).
    bool joinPending() const { return joinPending_ && status_ == Status::LoggedIn; }
    /// Stops waiting for a join answer that is not coming. A JoinAccepted that
    /// arrives afterwards still puts the client in the game: the server has
    /// placed the body by then, and that is the truth either way.
    /// Cancel the join.
    /// Time O(1), space O(1).
    void cancelJoin() { joinPending_ = false; }
    // Leave the game.
    // Time O(n), space O(bytes).
    void leaveGame();
    // Claim the trial reward.
    // Time O(bytes + frames), space O(bytes).
    void claimTrialReward(int floor);
    // Start the trial chamber.
    // Time O(bytes + frames), space O(bytes).
    void startTrialChamber();
    /// One of the Infinite's checkpoint requests (shared/game/checkpoints.h).
    /// `slot` is read for Teleport and Remove only.
    /// Request a checkpoint change.
    /// Time O(bytes + frames), space O(bytes).
    void requestCheckpoint(CheckpointOp op, int slot = 0);
    /// The discovered areas whose zones lie in the inclusive rectangle
    /// (shared/game/discovery.h); answered into discoveredAreas().
    /// Request the discovered areas.
    /// Time O(bytes + frames), space O(bytes).
    void requestDiscoveredAreas(int zoneX0, int zoneY0, int zoneX1, int zoneY1);
    /// The fullscreen map's Explore setting (net::SetExploring): sent when it
    /// changes, after every join and on entering another realm. Cheap to call
    /// every frame.
    /// Set the exploring.
    /// Time O(bytes + frames), space O(bytes).
    void setExploring(bool on);
    /// The title screen picker's selection (net::SetTitlePick): sent when it
    /// changes, and again on every new connection. Cheap to call every frame.
    /// Set the title pick.
    /// Time O(bytes + frames), space O(bytes).
    void setTitlePick(const std::string& spawnChoice, bool prestige = false);
    /// The areas this player's flower has discovered since the last call
    /// (AreaDiscovered), oldest first, for the minimap and the map to
    /// celebrate; each is handed out once.
    /// Take the fresh discoveries.
    /// Time O(1), space O(1).
    std::vector<std::uint64_t> takeFreshDiscoveries() { return std::exchange(freshDiscoveries_, {}); }
    /// Asks for every achievement's progress (net::RequestAchievements),
    /// answered into achievements().
    /// Request the list of achievements.
    /// Time O(bytes + frames), space O(bytes).
    void requestAchievements();
    /// Claims kAchievements[index]. The server checks it is complete.
    /// Claim the achievement.
    /// Time O(bytes + frames), space O(bytes).
    void claimAchievement(int index);
    /// Wears kAchievements[index]'s name style (net::SetNameStyle), or takes
    /// the worn one off for a negative index. The server checks the claim.
    /// Set the name style.
    /// Time O(bytes + frames), space O(bytes).
    void setNameStyle(int index);
    /// One entry per row of kAchievements, once the server has answered;
    /// empty before that.
    /// Get the achievements.
    /// Time O(1), space O(1).
    const std::vector<AchievementState>& achievements() const { return achievements_; }
    /// Complete and not yet claimed: what the strip button's badge counts.
    /// Get the claimable achievements.
    /// Time O(rows), space O(1).
    int claimableAchievements() const;
    // Send the player's controls.
    // Time O(bytes + frames), space O(bytes).
    void sendInput(const net::InputFrame&);
    // Send a chat message.
    // Time O(bytes + frames), space O(bytes).
    void sendChat(const std::string& text);
    // Delete the chat.
    // Time O(bytes + frames), space O(bytes).
    void deleteChat(std::uint64_t messageId);
    // Set the loadout slot.
    // Time O(bytes + frames), space O(bytes).
    void setLoadoutSlot(int slot, std::uint16_t petalIndex, Rarity rarity);
    // Swap the loadout slots.
    // Time O(bytes + frames), space O(bytes).
    void swapLoadoutSlots(int a, int b);
    /// Every slot of the top row trades places with the one below it.
    /// Swap the loadout rows.
    /// Time O(bytes + frames), space O(bytes).
    void swapLoadoutRows();
    /// Set the same normalized speed as /rot-speed, without a chat message.
    /// Time O(bytes + frames), space O(bytes).
    void setPetalSpinFraction(double fraction);
    /// Saved loadouts, numbered as loadoutPresetName numbers them. Saving
    /// stores the whole loadout on the account; loading re-equips it, and the
    /// server answers both with a Notice.
    /// Save the loadout preset.
    /// Time O(bytes + frames), space O(bytes).
    void saveLoadoutPreset(int preset);
    /// With `autoSave`, the server first saves the loadout into the preset it
    /// was last loaded from or saved to, when that is another one.
    /// Load the loadout preset.
    /// Time O(bytes + frames), space O(bytes).
    void loadLoadoutPreset(int preset, bool autoSave = false);
    /// Clicks the petal in an active loadout slot.
    ///
    /// What the browser build reaches with U + the slot's number. Only the
    /// petals that DO something when they are used answer to it
    /// (petalIsClickToUse in shared/game/config.h) and the server re-checks
    /// both that and the slot's reload, so this is a request, not a command --
    /// the bar sends it and waits to see what the snapshot says.
    /// Use the petal.
    /// Time O(bytes + frames), space O(bytes).
    void usePetal(int slot);
    // Request a crafting attempt.
    // Time O(bytes + frames), space O(bytes).
    void requestCraft(std::uint16_t petalIndex, Rarity rarity, int count);
    /// Buys one guaranteed upgrade of this petal from the oracle the body is
    /// standing at, for oracleCraftCost(rarity) of it.
    /// Request an oracle crafting attempt.
    /// Time O(bytes + frames), space O(bytes).
    void requestOracleCraft(std::uint16_t petalIndex, Rarity rarity);
    /// How long until the account may craft at an oracle again, counted down
    /// on this client's clock from the last profile; 0 when it may now.
    /// Get the oracle cooldown remaining time in milliseconds.
    /// Time O(1), space O(1).
    double oracleCooldownRemainingMillis() const;
    /// Hands one petal of this tier to the trader the body is standing at, for
    /// one coin of the same tier.
    /// Request a trade.
    /// Time O(bytes + frames), space O(bytes).
    void requestTrade(std::uint16_t petalIndex, Rarity rarity);
    /// How long until the account may trade again, counted down on this
    /// client's clock from the last profile; 0 when it may now.
    /// Get the trader cooldown remaining time in milliseconds.
    /// Time O(1), space O(1).
    double traderCooldownRemainingMillis() const;
    /// Runs recipe `recipe` of the assembler of tier `rarity` the body is
    /// standing at, `count` times.
    /// Request petal assembly.
    /// Time O(bytes + frames), space O(bytes).
    void requestAssemble(Rarity rarity, std::uint8_t recipe, std::uint16_t count);
    /// One stack of an Absorb request.
    struct AbsorbStack {
        std::uint16_t petalIndex = kNoPetal;
        Rarity rarity = Rarity::Common;
        std::uint32_t count = 0;
    };
    /// Exchanges petals in order up to the daily XP limit. The answer
    /// lands in absorbOutcome().
    /// Request petal absorption.
    /// Time O(stacks + bytes + frames), space O(bytes).
    void requestAbsorb(const std::vector<AbsorbStack>& stacks);
    /// Forges kTitanForgeCost apex of this petal into one universal at the
    /// titan the body is standing at.
    /// Request a Titan forge attempt.
    /// Time O(bytes + frames), space O(bytes).
    void requestTitanForge(std::uint16_t petalIndex);
    /// Asks the titan the body is standing at who holds this petal at
    /// universal. The answer lands in titanHolder(); the server drops a query
    /// that comes too soon after the last, so a caller asks again until one
    /// does.
    /// Request the Titan holder.
    /// Time O(bytes + frames), space O(bytes).
    void requestTitanHolder(std::uint16_t petalIndex);
    /// The last answer for this petal -- a username, or empty for nobody --
    /// or null when none has come back since it was last forgotten.
    /// Get the titan holder.
    /// Time O(1), space O(1) (expected).
    const std::string* titanHolder(std::uint16_t petalIndex) const;
    /// Milliseconds until the titan will forge this petal for anybody again,
    /// by its last answer: 0 when it will now, or has not said.
    /// Get the titan forge wait.
    /// Time O(1), space O(1) (expected).
    double titanForgeWait(std::uint16_t petalIndex) const;
    /// Forgets the answer for this petal, so the next look asks again.
    /// Forget the titan holder.
    /// Time O(1), space O(1) (expected).
    void forgetTitanHolder(std::uint16_t petalIndex) { titanHolders_.erase(petalIndex); }
    // Request a respawn.
    // Time O(bytes + frames), space O(bytes).
    void requestRespawn();
    // Ping the server.
    // Time O(bytes + frames), space O(bytes).
    void sendPing();
    /// Tells the server what the held Profile's bag and bar fold to
    /// (net::ProfileDigest), so it can send the real one back when they have
    /// drifted apart. Nothing while signed out.
    /// Send the profile check.
    /// Time O(n), space O(bytes).
    void sendProfileCheck();
    /// Buys the NEXT tier of a branch. The server refuses anything else, so
    /// the panel never has to guess whether a jump would be allowed.
    /// Request a skill upgrade.
    /// Time O(bytes + frames), space O(bytes).
    void requestUpgradeSkill(SkillId skill, int tier);
    /// Refunds an owned tier and any tiers that require it.
    void requestRefundSkill(SkillId skill, int tier);
    // Request a skill reset.
    // Time O(bytes + frames), space O(bytes).
    void requestResetSkills();
    /// Buys a petal. `offerSlot` is which card of the rotating store was
    /// clicked; the default buys at the full ladder price. Either way the
    /// price is the server's to decide -- the slot says which card, not what
    /// it costs.
    /// Request a petal purchase.
    /// Time O(bytes + frames), space O(bytes).
    void requestBuyPetal(std::uint16_t petalIndex, Rarity rarity, int offerSlot = -1);
    /// One kill-coin roll (net::ClientMessage::RollKillCoins).
    /// Request a kill coin roll.
    /// Time O(bytes + frames), space O(bytes).
    void requestRollKillCoins();
    /// Redeems a star code. The answer lands in shopOutcome().
    /// Request code redemption.
    /// Time O(bytes + frames), space O(bytes).
    void requestRedeemCode(const std::string& code);
    /// Changes this session's account password. The answer lands in
    /// passwordOutcome(); on success the server also hands back a replacement
    /// session token, because the change revokes the one this client holds.
    /// Which account it is is the session's to say, so no name goes with it.
    /// Request a password change.
    /// Time O(bytes + frames), space O(bytes).
    void requestChangePassword(const std::string& current, const std::string& next);
    /// Offers an authored skin to the shared catalog. The server re-sanitizes
    /// and assigns the id, so nothing here is authoritative -- the studio runs
    /// the same check first only so a rejection is instant.
    /// Request the admin tools.
    /// Time O(bytes + nodes * log fields + frames), space O(bytes + depth).
    void requestAdminTools(const Json&);
    // Poll the remaining seconds.
    // Time O(1), space O(1).
    double pollRemainingSeconds() const;
    // Check whether the poll is visible.
    // Time O(log fields), space O(1).
    bool pollVisible() const {
        return adminTools("poll")["active"].asBool() && !adminTools("poll")["voted"].asBool() &&
               pollRemainingSeconds() > 0;
    }
    // Take the market request.
    // Time O(1), space O(1).
    bool takeMarketRequest() {
        bool r = marketRequested_;
        marketRequested_ = false;
        return r;
    }
    // Check the market orders requested.
    // Time O(1), space O(1).
    bool marketOrdersRequested() const { return marketOrders_; }
    // Take the poll creator request.
    // Time O(1), space O(1).
    bool takePollCreatorRequest() {
        const bool result = pollCreatorRequested_;
        pollCreatorRequested_ = false;
        return result;
    }
    /// Whether `/admin history` was answered since the last call: what opens
    /// the admin log menu. Its pages are adminTools("admin_history").
    /// Take the admin history request.
    /// Time O(1), space O(1).
    bool takeAdminHistoryRequest() {
        const bool result = adminHistoryRequested_;
        adminHistoryRequested_ = false;
        return result;
    }
    /// The card `/profile` last answered. Kept until the next answer replaces
    /// it, so a panel that is closed and reopened shows the same one.
    /// Get the player profile view.
    /// Time O(1), space O(1).
    const PlayerProfileView& playerProfileView() const { return playerProfileView_; }
    /// True once for each answer that arrived: the menus open the card on it.
    /// Take the player profile request.
    /// Time O(1), space O(1).
    bool takePlayerProfileRequest() {
        const bool result = playerProfileRequested_;
        playerProfileRequested_ = false;
        return result;
    }
    // Get the admin tools.
    // Time O(log fields), space O(1).
    const Json& adminTools(const std::string& kind) const { return adminTools_[kind]; }
    /// A Petal or a Mob design (SkinKind) goes with its `stats`; a Skin's are
    /// not sent.
    /// Publish the skin.
    /// Time O(bytes + T), space O(bytes + S).
    void publishSkin(const std::string& name, const std::vector<SkinShape>& shapes,
                     SkinKind kind = SkinKind::Skin, const CreationStats& stats = {});
    /// Replaces the name and shapes of a skin this account published, on the
    /// same terms: the catalog's copy changes when the server's SkinPublished
    /// for that id comes back, and not before. `stats` is kept only for a
    /// Petal or a Mob design: the server keeps the kind the skin has.
    /// Edit the skin.
    /// Time O(bytes + T), space O(bytes + S).
    void editSkin(const std::string& id, const std::string& name, const std::vector<SkinShape>& shapes,
                  const CreationStats& stats = {});
    /// Wears a published skin, or takes the current one off when `id` is empty.
    /// The local field moves immediately: the reference equips optimistically
    /// and the server's answer is the persistence, not the confirmation.
    /// Equip the skin.
    /// Time O(bytes + frames), space O(bytes).
    void equipSkin(const std::string& id);
    // Delete the skin.
    // Time O(bytes + frames), space O(bytes).
    void deleteSkin(const std::string& id);
    /// Likes, dislikes or (None) un-votes a published skin. Nothing moves here:
    /// the counts and this account's vote change when the server answers, so a
    /// refused vote -- a guest's, an author's own -- never shows as cast.
    /// Vote the skin.
    /// Time O(bytes + frames), space O(bytes).
    void voteSkin(const std::string& id, SkinVote vote);
    /// Stars or unstars a published skin, on the same terms as voteSkin.
    /// Update the favorite skin.
    /// Time O(bytes + frames), space O(bytes).
    void favoriteSkin(const std::string& id, bool favorite);
    /// `includeAdmins` is the "Show Admins on Leaderboard" switch: without it
    /// the server leaves admin accounts off the board.
    /// Request the leaderboard.
    /// Time O(bytes + frames), space O(bytes).
    void requestLeaderboard(bool includeAdmins = false);
    /// Ask for this week's board. Answered with a WeeklyBoard.
    void requestWeeklyBoard(bool includeAdmins = false);
    /// Tells the server whether to send the mob damage board, and whether it
    /// should cover Super mobs. Sends only when something changes; a fresh
    /// connection starts at "both" on both sides.
    /// Set the mob damage board prefs.
    /// Time O(bytes + frames), space O(bytes).
    void setMobDamageBoardPrefs(bool wanted, bool includeSuper);
    /// Asks for one page of the global notification feed, newest first.
    /// `beforeMillis` of 0 asks for the newest page; anything else pages back
    /// past the oldest entry already held, as the browser's `?before=` does.
    /// Request the notifications.
    /// Time O(bytes + frames), space O(bytes).
    void requestNotifications(int limit, double beforeMillis);

    // Request creation of a guild.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildCreate(const std::string& tag, const std::string& displayName = {});
    // Request a guild update.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildEdit(const std::string& displayName, const std::string& description);
    // Request a guild invitation.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildInvite(const std::string& username);
    // Request acceptance of a guild invitation.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildAccept();
    // Request a declined guild invitation.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildDecline();
    // Request removal of a guild member.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildKick(const std::string& username);
    // Request departure from a guild.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildLeave();
    // Request squad invitations for the guild.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildSquadAll();
    // Request a squad invitation for a guild member.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildInviteToSquad(const std::string& username);
    // Request a guild officer change.
    // Time O(bytes + frames), space O(bytes).
    void requestGuildSetOfficer(const std::string& username, bool officer);

    // -- the admin database editor -------------------------------------------
    //
    // Requests, all of them: the server re-checks the account's admin flag on
    // every one and answers into adminDb(). Nothing here is applied locally
    // first -- what the panel shows is what the server says it stored.

    /// One page of accounts whose names contain `search`. Offset 0 starts a
    /// new list; any other offset asks for the page after the rows held.
    /// Update the admin database list.
    /// Time O(bytes + accounts + frames), space O(bytes).
    void adminDbList(const std::string& search, std::uint32_t offset);
    // Update the admin database tables.
    // Time O(bytes + frames), space O(bytes).
    void adminDbTables();
    /// Makes this the open document and asks for it. Whatever was open is
    /// dropped at once, so a slow answer cannot paint the old one under the
    /// new name.
    /// Update the admin database open.
    /// Time O(items + steps * bytes + frames), space O(bytes).
    void adminDbOpen(net::AdminDbScope, const std::string& key);
    // Update the admin database close.
    // Time O(items), space O(1).
    void adminDbClose();
    /// One node of the open document: what opening an unloaded row asks for.
    /// Update the admin database fetch.
    /// Time O(steps * bytes + frames), space O(bytes) (amortized).
    void adminDbFetch(const net::AdminDbPath&);
    /// `json` is the new value as JSON text, which the server parses.
    /// Update the admin database set.
    /// Time O(steps * bytes + frames), space O(bytes).
    void adminDbSet(const net::AdminDbPath&, const std::string& json);
    /// The text view's save: the value at `path` as it was opened and as it
    /// was edited, both JSON (see AdminDbOp::Patch). False, and nothing sent,
    /// when either is longer than one message may carry.
    /// Check the admin database patch.
    /// Time O(steps * bytes + frames), space O(bytes).
    bool adminDbPatch(const net::AdminDbPath&, const std::string& baseJson,
                      const std::string& editedJson);
    // Update the admin database remove.
    // Time O(steps * bytes + frames), space O(bytes).
    void adminDbRemove(const net::AdminDbPath&);
    // Update the admin database set password.
    // Time O(bytes + frames), space O(bytes).
    void adminDbSetPassword(const std::string& username, const std::string& password);
    // Update the admin database sign out.
    // Time O(bytes + frames), space O(bytes).
    void adminDbSignOut(const std::string& username);
    // Get the admin database.
    // Time O(1), space O(1).
    AdminDbState& adminDb() { return adminDb_; }
    // Get the admin database.
    // Time O(1), space O(1).
    const AdminDbState& adminDb() const { return adminDb_; }

    // -- the admin dashboard -------------------------------------------------
    //
    // Requests as well: the server checks the console's standing on every one
    // and answers into adminDashboard(). A player is named by the connection
    // the list gave, never by a name for the server to resolve again -- and
    // with the account name the row carried, which the server holds the id to
    // (shared/net/admin_dashboard.h says why an id alone is not enough).

    /// One page of the flowers in the world whose account or nameplate holds
    /// `search`. Offset 0 starts a new list; any other asks for the page after
    /// the rows held.
    /// Update the admin dashboard players.
    /// Time O(bytes + players + frames), space O(bytes).
    void adminDashboardPlayers(const std::string& search, std::uint32_t offset);
    /// One page of a player's bag: the row's connection, and its account
    /// name. A different player, or offset 0, starts over; any other offset
    /// asks for the page after the stacks held.
    /// Update the admin dashboard inventory.
    /// Time O(stacks + bytes + frames), space O(bytes).
    void adminDashboardInventory(net::ConnectionId player, const std::string& username,
                                 std::uint32_t offset);
    /// Asks to steer that player's flower, named as the bag is. The answer
    /// lands in the result fields; the control state itself arrives when -- if
    /// -- it starts.
    /// Update the admin control.
    /// Time O(bytes + frames), space O(bytes).
    void adminControl(net::ConnectionId player, const std::string& username);
    /// Asks to give the steered flower back.
    /// Update the admin release.
    /// Time O(bytes + frames), space O(bytes).
    void adminRelease();
    // Get the admin dashboard.
    // Time O(1), space O(1).
    const AdminDashboardState& adminDashboard() const { return adminDashboard_; }
    /// Whether this client is steering another player's flower right now --
    /// which is when the snapshot's self block describes THAT flower and not
    /// this account's own.
    /// Check the controlling flower.
    /// Time O(1), space O(1).
    bool controllingFlower() const { return adminDashboard_.control.active; }
    // Get the admin announcement.
    // Time O(1), space O(1).
    const AdminAnnouncement& adminAnnouncement() const { return adminAnnouncement_; }

    // -- state -------------------------------------------------------------
    // Get the view.
    // Time O(1), space O(1).
    WorldView& view() { return view_; }
    // Get the view.
    // Time O(1), space O(1).
    const WorldView& view() const { return view_; }
    /// The map grid the server sent, plus the collision SHAPES this client
    /// read out of its own copy of the map. See setWorldMaps().
    /// Get the terrain.
    /// Time O(1), space O(1).
    const Terrain& terrain() const { return terrain_; }
    /// Lets this client's endless-realm collision chunks go once they are
    /// `keepChunks` from `around` (the minimap is all that reads them here).
    /// Trim the endless terrain.
    /// Time O(T), space O(S) (including streamChunks()).
    void trimEndlessTerrain(Vec2 around, int keepChunks) {
        const Realm realm = view().realm();
        if (terrain_.isEndless(realm)) terrain_.streamChunks(realm, {around}, 0, keepChunks, 0);
    }

    /// Every map staged beside this client, which is where the COLLISION
    /// SHAPES of the realm it is playing in come from.
    ///
    /// The grid over the wire is one value per cell -- ground, wall, water --
    /// and that is all it can be: the shapes a cell actually blocks with are
    /// polygons, thousands of them, and they are already in the map file both
    /// ends ship. So the wire stays the authoritative COARSE view and the
    /// dimensions, and the exact geometry is rebuilt locally from the file,
    /// which the handshake's content hash has already proved identical to the
    /// server's -- the map AND the tileset it names, which is where the shapes
    /// are (ContentRegistry::foldMapsIntoHash).
    ///
    /// Optional: a client that sets none (and one whose data directory has no
    /// map for the realm it is dropped into) collides against whole cells
    /// instead -- see installLocalCollision(). The pointer is borrowed and
    /// must outlive the connection; App owns the one this client uses.
    /// Set the world maps.
    /// Time O(1), space O(1).
    void setWorldMaps(const WorldMaps* maps) { worldMaps_ = maps; }
    // Get the world maps.
    // Time O(1), space O(1).
    const WorldMaps* worldMaps() const { return worldMaps_; }

    /// The admin arena's Tiled map, rebuilt here from the layout the server
    /// sent with its grid (shared/game/admin_arena.h) -- the same build the
    /// server collides with. An object at a fixed address, so the renderer can
    /// hold it; it has no layers until an arena grid has arrived and built.
    /// Get the admin arena map.
    /// Time O(1), space O(1).
    const MapData& adminArenaMap() const { return *adminArenaMap_; }
    /// Moves every time adminArenaMap() is rebuilt.
    /// Get the admin arena revision.
    /// Time O(1), space O(1).
    const std::uint32_t& adminArenaRevision() const { return adminArenaRevision_; }

    /// True once after the body was moved to another realm -- through a
    /// teleporter, which leads to another map. Consumed by the App, which
    /// snaps the camera onto the arrival this hands back (the same point
    /// arrival() reports): easing across two coordinate spaces sweeps the view
    /// over a world the flower is not in.
    /// Take the realm change.
    /// Time O(1), space O(1).
    bool takeRealmChange(Vec2& arrivalOut) {
        if (!realmChanged_) return false;
        realmChanged_ = false;
        arrivalOut = realmArrival_;
        return true;
    }
    /// True once after the server reported this client's flower was moved by
    /// a teleport (ServerMessage::Teleported) -- a pad, a nest, an admin.
    /// Consumed by the App, which plays the iris over the jump. Arrives before
    /// the RealmChange of a jump to another map, so the frame on screen when
    /// this is taken is still the one from before it.
    /// Take the teleported.
    /// Time O(1), space O(1).
    bool takeTeleported() {
        const bool was = teleported_;
        teleported_ = false;
        return was;
    }
    /// Where the server last put this flower's body -- the join's spawn, or a
    /// realm change's arrival -- for the frames between that message and the
    /// first snapshot of the new body. The view's own self position is zero
    /// until a snapshot places it, and a camera pinned to zero draws the
    /// map's corner. See selfPlaced().
    /// Get the arrival.
    /// Time O(1), space O(1).
    Vec2 arrival() const { return realmArrival_; }
    /// True once a snapshot has placed the body the view is drawing; until
    /// then arrival() is the only honest position for it.
    /// Check the self placed.
    /// Time O(1), space O(1).
    bool selfPlaced() const { return view_.self().netId != 0; }
    // Get the profile.
    // Time O(1), space O(1).
    const Profile& profile() const { return profile_; }
    // Get the boost.
    // Time O(1), space O(1).
    BoostView& boost() { return boost_; }
    // Get the boost.
    // Time O(1), space O(1).
    const BoostView& boost() const { return boost_; }
    // Get the session token.
    // Time O(1), space O(1).
    const std::string& sessionToken() const { return sessionToken_; }
    // Get the chat.
    // Time O(1), space O(1).
    const std::vector<ChatLine>& chat() const { return chat_; }
    /// How many lines this transcript has ever taken, trimmed ones included.
    /// chat().size() stops answering that at the cap, and a reader scrolled
    /// back through the box needs to know a line ARRIVED, not that the vector
    /// grew.
    /// Get the chat sequence.
    /// Time O(1), space O(1).
    std::uint64_t chatSequence() const { return chatSeq_; }
    /// Who the latest whisper was from or to, which is who the chat box's
    /// Whisper channel answers. Empty until one has passed either way.
    /// Get the whisper partner.
    /// Time O(1), space O(1).
    const std::string& whisperPartner() const { return whisperPartner_; }
    /// Makes `name` who the Whisper tab talks to, before a word was said.
    /// Set the whisper partner.
    /// Time O(bytes), space O(bytes).
    void setWhisperPartner(const std::string& name) { whisperPartner_ = name; }
    /// The same lines, as the world-anchored bubbles over the flowers that
    /// said them. Aged by ageChatBubbles(), drawn by the world renderer.
    /// Get the chat bubbles.
    /// Time O(1), space O(1).
    const ChatBubbles& chatBubbles() const { return chatBubbles_; }
    // Advance the chat bubbles.
    // Time O(items), space O(1).
    void ageChatBubbles(double dtSeconds) { chatBubbles_.update(dtSeconds); }
    // Get the daily streak.
    // Time O(1), space O(1).
    const DailyStreak& dailyStreak() const { return dailyStreak_; }

    /// Every published skin the server has told this client about, the one this
    /// account is wearing, and whether it may take other people's skins down.
    ///
    /// Not the whole catalogue: the skin this account wears (sent at sign-in),
    /// the ones on flowers it has seen (asked for as they appear -- a skin
    /// nobody has been sent cannot be drawn), every page the Browse tab
    /// loaded, and every skin published since. The world renderer resolves a
    /// wearer's id through it; the Browse tab lists skinBrowse() instead.
    /// Get the skin catalog.
    /// Time O(1), space O(1).
    const std::vector<CustomSkin>& skinCatalog() const { return skinCatalog_; }
    /// A skin-studio design put, edited or retired: a petal or a mob index.
    struct ChangedDesign {
        bool petal = false;
        std::uint16_t index = 0;
    };
    /// The designs changed since the last call: what the sprite cache has to
    /// compile again.
    /// Take the changed creation designs.
    /// Time O(1), space O(1).
    std::vector<ChangedDesign> takeChangedCreationDesigns() {
        std::vector<ChangedDesign> out;
        out.swap(creationDesignsChanged_);
        return out;
    }
    // Find the skin.
    // Time O(items * bytes), space O(1).
    const CustomSkin* findSkin(const std::string& id) const;
    /// Whether the skin `id` exists, for a caller that needs it and may be
    /// without it: Unknown asks the server (FetchSkins), so call it every
    /// frame until it says one of the others. Gone is the server's word.
    enum class SkinPresence : std::uint8_t { Unknown, Held, Gone };
    // Require the skin.
    // Time O(n^2), space O(bytes) (expected).
    SkinPresence requireSkin(const std::string& id);
    // Get the equipped skin ID.
    // Time O(1), space O(1).
    const std::string& equippedSkinId() const { return equippedSkinId_; }
    // Check whether the player is a skin admin.
    // Time O(1), space O(1).
    bool isSkinAdmin() const { return skinAdmin_; }
    /// Whether the server says this account is a chat moderator, from the same
    /// SkinCatalog byte: what offers the /mod rows (admins see them as well).
    /// Check whether the player is a chat moderator.
    /// Time O(1), space O(1).
    bool isChatModerator() const { return chatModerator_; }
    /// This account's vote on skin `id`, and whether it starred it: the
    /// server's word, from the SkinCatalog and every SkinOpinion since.
    /// Get the skin vote.
    /// Time O(bytes), space O(1) (expected).
    SkinVote skinVote(const std::string& id) const;
    // Check for a favorite skin.
    // Time O(bytes), space O(1) (expected).
    bool isFavoriteSkin(const std::string& id) const;

    /// The Browse tab's list: the server's pages of one sort and search, in
    /// the server's order, as far as they have been loaded.
    struct SkinBrowse {
        /// Skins, petal designs or mob designs: each is its own listing.
        SkinKind kind = SkinKind::Skin;
        SkinSort sort = SkinSort::Newest;
        /// skinSearchNeedle() of the search.
        std::string needle;
        std::vector<CustomSkin> skins;
        /// How many the listing holds, loaded or not.
        std::uint32_t total = 0;
        /// The first page has arrived: until then an empty list is not news.
        bool loaded = false;
        /// A page has been asked for and has not arrived.
        bool pending = false;
    };
    /// Asks for the listing `sort` + `search` of `kind`, starting it over
    /// when any differs from the one held, and for its next kSkinPageSize
    /// skins when `more` is set and some are left. Meant to be called every
    /// frame the tab is shown: it sends only what is missing, one page at a
    /// time.
    /// Update the browse skins.
    /// Time O(bytes + frames), space O(bytes).
    void browseSkins(SkinSort sort, const std::string& search, bool more,
                     SkinKind kind = SkinKind::Skin);
    // Get the skin browse.
    // Time O(1), space O(1).
    const SkinBrowse& skinBrowse() const { return skinBrowse_; }

    /// Puts a locally generated System line in the transcript. Every notice
    /// the reference makes, its own included, is a chat line and nothing more.
    /// The one banner this client raises is an admin's announcement -- see
    /// adminAnnouncement() -- and that arrives as a chat line as well.
    /// Add the system message.
    /// Time O(bytes + T), space O(bytes + S) (including pushChat()).
    void addSystemMessage(const std::string& text);
    /// The same, under a chosen sender. The studio reports its own failures as
    /// lines from "Skins", exactly as the reference does, so the author is not
    /// always "System". A screenshot run seeds other channels through it.
    /// Add the local chat.
    /// Time O(bytes + T), space O(bytes + S) (including pushChat()).
    void addLocalChat(const std::string& author, const std::string& text,
                      net::ChatChannel channel = net::ChatChannel::System);

    /// The mean of the last ten round trips, which is what the readout shows:
    /// a single sample jitters too much to read, and the quality band below is
    /// derived from the same average so the two never disagree.
    /// Get the average ping time in milliseconds.
    /// Time O(1), space O(1).
    double averagePingMillis() const { return averagePingMillis_; }
    /// Moves every time this client dials a server: a connect, a redial, and
    /// a Redirect to another server of a sharded game. Whatever is averaged
    /// over one server's figures -- the debug panel's server graphs -- starts
    /// over when it moves rather than splicing two servers into one line.
    /// Get the server epoch.
    /// Time O(1), space O(1).
    std::uint32_t serverEpoch() const { return serverEpoch_; }
    /// "good", "medium" or "slow", at the reference's 100 ms / 200 ms bands.
    /// Get the connection quality.
    /// Time O(1), space O(1).
    const char* connectionQuality() const;

    /// One opcode's share of the wire over the last window.
    struct WireEvent {
        const char* name = "";
        std::uint32_t bytes = 0;
        bool incoming = false;
    };
    /// Totals the bytes seen since the last call, fills `top` with the
    /// heaviest events first, and resets the counters -- so the caller is
    /// asking for bytes per window, and should ask once a second.
    ///
    /// Bytes are real framed sizes, not an estimate: both the send path and
    /// the dispatch have the encoded buffer in hand when they count it.
    /// Take the wire stats.
    /// Time O(bytes + items log items), space O(items) (amortized).
    void takeWireStats(std::uint32_t& inBytes, std::uint32_t& outBytes, std::vector<WireEvent>& top,
                       std::size_t topCount = 5);

    /// The server's own memory and tick cost, from the last DebugStats.
    struct ServerDebugStats {
        double residentBytes = 0;
        double heapBytes = 0;
        double tickAvgMillis = 0;
        double tickMaxMillis = 0;
        /// How many ticks the second held, and where their time went: one
        /// entry per phase that ran, in the order the server runs them, with
        /// `other` (the tick time no phase stamp covers) last. `totalMillis`
        /// over `ticks` is the phase's share of the average tick; `runs` is how
        /// many of those ticks it ran in, and `maxMillis` its worst one.
        struct TickPhase {
            std::string name;
            double totalMillis = 0;
            double maxMillis = 0;
            int runs = 0;
        };
        int ticks = 0;
        std::vector<TickPhase> phases;
    };
    /// True exactly once per DebugStats, so the panel appends one graph sample
    /// per packet rather than resampling whatever it last saw.
    /// Take the server debug stats.
    /// Time O(1), space O(1).
    bool takeServerDebugStats(ServerDebugStats& out);

    // Get the leaderboard.
    // Time O(1), space O(1).
    const std::vector<LeaderboardRow>& leaderboard() const { return leaderboard_; }
    // Get the mob damage board.
    // Time O(1), space O(1).
    const MobDamageBoardState& mobDamageBoard() const { return mobDamageBoard_; }
    // Get the checkpoints.
    // Time O(1), space O(1).
    CheckpointState& checkpoints() { return checkpoints_; }
    // Get the checkpoints.
    // Time O(1), space O(1).
    const CheckpointState& checkpoints() const { return checkpoints_; }
    // Get the discovered areas.
    // Time O(1), space O(1).
    const DiscoveredAreasState& discoveredAreas() const { return discoveredAreas_; }
    /// True between asking for the board and the answer arriving.
    /// Check whether the leaderboard is pending.
    /// Time O(1), space O(1).
    bool leaderboardPending() const { return leaderboardPending_; }
    const WeeklyBoardState& weeklyBoard() const { return weeklyBoard_; }
    bool weeklyBoardPending() const { return weeklyBoardPending_; }
    /// How many accounts the server holds, and how many of them authenticated
    /// in the last day. The second is 0 for a non-admin, which is how the
    /// browser's payload leaves the field out.
    /// Get the total accounts.
    /// Time O(1), space O(1).
    std::uint32_t totalAccounts() const { return totalAccounts_; }
    // Get the daily active users.
    // Time O(1), space O(1).
    std::uint32_t dailyActiveUsers() const { return dailyActiveUsers_; }

    // Get the notifications.
    // Time O(1), space O(1).
    const std::vector<NotificationEntry>& notifications() const { return notifications_; }
    /// True between asking for a page and the answer arriving.
    /// Check whether the notifications are pending.
    /// Time O(1), space O(1).
    bool notificationsPending() const { return notificationsPending_; }
    /// True while there may be an older page to ask for. Starts true and is
    /// only ever answered by a reply, exactly as the reference's `hasMore` is:
    /// a panel opening for the first time draws its loading footer on the
    /// strength of it.
    /// Check the notifications have more.
    /// Time O(1), space O(1).
    bool notificationsHaveMore() const { return notificationsMore_; }
    /// Bumped whenever the feed is replaced or grown. What it is for is the
    /// unread badge on the notifications button: recounting the feed against
    /// the read marks every frame is work with an answer that only changes
    /// when a page lands, and this is how a reader knows one did.
    /// Get the notifications revision.
    /// Time O(1), space O(1).
    std::uint32_t notificationsRevision() const { return notificationsRevision_; }

    // Get the squad.
    // Time O(1), space O(1).
    const SquadState& squad() const { return squad_; }

    // Get the guild.
    // Time O(1), space O(1).
    const GuildState& guild() const { return guild_; }
    // Get the friends.
    // Time O(1), space O(1).
    const FriendsState& friends() const { return friends_; }
    /// True when `netId` is the body of one of this player's online guildmates.
    /// Check whether the player is a guildmate.
    /// Time O(ids), space O(1).
    bool isGuildmate(std::uint32_t netId) const {
        if (netId == 0) return false;
        for (const std::uint32_t id : guildmateIds_) {
            if (id == netId) return true;
        }
        return false;
    }
    /// Mutable because the panel answers an invite locally the moment it sends
    /// the reply, exactly as the reference clears `pendingInvite` on click.
    /// Get the guild invite.
    /// Time O(1), space O(1).
    GuildInvite& guildInvite() { return guildInvite_; }
    // Get the guild invite.
    // Time O(1), space O(1).
    const GuildInvite& guildInvite() const { return guildInvite_; }
    /// Mutable for the same reason: the card is taken down the moment it is
    /// answered, without waiting for the server to say so.
    /// Get the squad invite.
    /// Time O(1), space O(1).
    SquadInvite& squadInvite() { return squadInvite_; }
    // Get the squad invite.
    // Time O(1), space O(1).
    const SquadInvite& squadInvite() const { return squadInvite_; }

    /// The last craft result. The panel clears `pending` once it has started
    /// the animation for it.
    /// Get the craft outcome.
    /// Time O(1), space O(1).
    CraftOutcome& craftOutcome() { return craftOutcome_; }
    /// The last oracle result, read and cleared the same way.
    /// Get the oracle outcome.
    /// Time O(1), space O(1).
    OracleOutcome& oracleOutcome() { return oracleOutcome_; }
    /// The last trade result, read and cleared the same way.
    /// Get the trade outcome.
    /// Time O(1), space O(1).
    TradeOutcome& tradeOutcome() { return tradeOutcome_; }
    /// The last titan forge result, read and cleared the same way.
    /// Get the titan forge outcome.
    /// Time O(1), space O(1).
    TitanForgeOutcome& titanForgeOutcome() { return titanForgeOutcome_; }
    /// The last Assemble result, read and cleared the same way.
    /// Assemble the outcome.
    /// Time O(1), space O(1).
    AssembleOutcome& assembleOutcome() { return assembleOutcome_; }
    /// The last Absorb result, read and cleared the same way.
    /// Get the absorb outcome.
    /// Time O(1), space O(1).
    AbsorbOutcome& absorbOutcome() { return absorbOutcome_; }

    /// The last purchase or code redemption. The shop panel clears `pending`
    /// once it has raised the modal for it.
    /// Get the shop outcome.
    /// Time O(1), space O(1).
    ShopOutcome& shopOutcome() { return shopOutcome_; }
    KillCoinOutcome& killCoinOutcome() { return killCoinOutcome_; }

    /// The last change-password answer. The Account panel clears `pending`
    /// once it has put the line under its form.
    /// Get the password outcome.
    /// Time O(1), space O(1).
    PasswordOutcome& passwordOutcome() { return passwordOutcome_; }
    /// The last set-username answer, read and cleared the same way.
    /// Get the username outcome.
    /// Time O(1), space O(1).
    UsernameOutcome& usernameOutcome() { return usernameOutcome_; }
    /// The last sign-in refused while this client was signed in already.
    /// Switch the outcome.
    /// Time O(1), space O(1).
    SwitchOutcome& switchOutcome() { return switchOutcome_; }

    /// Set once each time the server issued a REPLACEMENT session token for a
    /// session this client is already in -- which a password change does, and
    /// nothing else does yet. Read and cleared by the app, whose business the
    /// stored token is; a client that missed it would keep writing the revoked
    /// token to disk and be asked to log in again on its next start.
    bool sessionTokenRenewed = false;

    /// Set once each time the server signed this client out because the
    /// account was logged out from another connection. NetClient has already
    /// forgotten the account by then; the app still has to leave the screen it
    /// is on and empty the token file, which are its business, not this one's.
    bool signedOutElsewhere = false;

    /// Set once each time the server signed this client out because the same
    /// account signed in on another connection -- another tab, another device.
    /// The socket is already down and deliberately NOT being redialled; the
    /// account's token is kept, because it is still good and redial() is how
    /// the player takes the account back. The reason is in lastError().
    bool sessionReplaced = false;

    /// Set once each time the server took this client's body out of the world
    /// on its own (ServerMessage::LeftWorld) -- a talent reset in a prestige
    /// biome. NetClient has already forgotten the world; the app still has to
    /// put the title screen up.
    bool leftWorld = false;

    /// Set when the server reports the player died; cleared by respawning, or
    /// by a yggdrasil raising this body back up.
    /// Check whether the player is dead.
    /// Time O(1), space O(1).
    bool dead() const { return dead_; }

    /// The black portal /admin start_waves opened, on whichever map it is.
    struct RiftView {
        bool open = false;
        Realm realm = Realm::Overworld;
        Vec2 position;
        double radius = 0.0;
    };
    // Get the rift.
    // Time O(1), space O(1).
    const RiftView& rift() const { return rift_; }

    /// The game of waves this flower is in; `known` is false outside one.
    struct WaveView {
        struct Group {
            std::uint16_t mobIndex = 0;
            Rarity rarity = Rarity::Common;
            std::uint16_t count = 0;
        };
        bool known = false;
        WavePhase phase = WavePhase::Idle;
        WaveBiome biome = WaveBiome::Garden;
        int wave = 0;
        double timer = 0.0;
        double redTimer = 0.0;
        double radius = kWavesStartRadius;
        std::vector<Group> groups;
    };
    // Get the wave.
    // Time O(1), space O(1).
    const WaveView& wave() const { return wave_; }

    struct TrialProgressView {
        bool known = false;
        bool discovered = false;
        std::uint32_t season = 0;
        int unlockedFloor = 1;
        TrialBuffKind buff = kTrialActiveBuff;
        std::array<bool, kTrialFloorCount> cleared{};
        std::array<int, kTrialFloorCount> bestStars{};
        std::array<bool, kTrialFloorCount> claimable{};
        /// The run a server restart stopped, which starting this floor
        /// resumes; 0 when there is none.
        int parkedFloor = 0;
        int parkedChamber = 0;
    };
    // Get the trial progress.
    // Time O(1), space O(1).
    const TrialProgressView& trialProgress() const { return trialProgress_; }

    struct TrialRewardReceipt {
        bool known = false;
        bool ok = false;
        int floor = 0;
        std::uint32_t stars = 0;
        double xp = 0.0;
        std::string petal;
        std::uint32_t petals = 0;
        bool fullBonus = false;
        std::string reason;
    };
    // Get the trial reward.
    // Time O(1), space O(1).
    const TrialRewardReceipt& trialReward() const { return trialReward_; }

    struct TrialView {
        bool known = false;
        TrialPhase phase = TrialPhase::Idle;
        int floor = 0;
        int chamber = 0;
        TrialChallenge challenge = TrialChallenge::Defeat;
        int stars = 0;
        int chamberStars = 0;
        int deaths = 0;
        WaveBiome biome = WaveBiome::Garden;
        TrialBuffKind buff = kTrialActiveBuff;
        double elapsed = 0.0;
        double threeStar = 0.0;
        double failure = 0.0;
        double reviveRemaining = 0.0;
        double radius = kTrialArenaRadius;
        int killed = 0; ///< The chamber's mobs down so far, every wave counted.
        int total = 0;  ///< The chamber's mobs in all.
    };
    // Get the trial.
    // Time O(1), space O(1).
    const TrialView& trial() const { return trial_; }
    // Get the killer name.
    // Time O(1), space O(1).
    const std::string& killerName() const { return killerName_; }

    /// Set once each time a yggdrasil raised this body. Cleared by whoever
    /// reads it, like `reconnected`: the socket knows the player is alive
    /// again, but only the app can take the death screen down -- and it must
    /// not confuse this with `--dead`, which puts that screen up with no death
    /// behind it at all.
    bool revived = false;

    /// Set when an auth attempt finished. The UI reads and clears it.
    bool authAnswered = false;
    net::AuthStatus authStatus = net::AuthStatus::Ok;
    std::string authMessage;

    /// The content hash this client loaded, sent in the handshake so a server
    /// with different mob/petal data can say so instead of quietly disagreeing.
    std::uint32_t contentHash = 0;

    // net::TransportHandler
    // Handle a new connection.
    // Time O(bytes + strings + frames), space O(bytes).
    void onConnect(net::Connection&) override;
    // Process an incoming message.
    // Time O(bytes + log fields + T), space O(bytes + S).
    void onMessage(net::Connection&, ByteReader&) override;
    // Clean up after a disconnect.
    // Time O(entries + bytes + T), space O(bytes + S).
    void onDisconnect(net::Connection&, const std::string& reason) override;

  private:
    // Send a packet to the server.
    // Time O(bytes + frames), space O(bytes) (amortized).
    void send(ByteWriter&);
    // Start the message.
    // Time O(bytes), space O(1).
    void beginMessage(ByteWriter&, net::ClientMessage);
    /// The client half of a logout: drops every scrap of the account without
    /// telling the server anything. logout() sends first; a sign-out the
    /// server announced has nothing to send.
    /// Forget the account.
    /// Time O(n), space O(1).
    void forgetAccount();

    // Finish the server handshake.
    // Time O(bytes), space O(bytes).
    void handleWelcome(ByteReader&);
    /// A sharded game's server is done with this socket: the session goes on
    /// at another server's port (net::ServerMessage::Redirect).
    /// Follow the server redirect.
    /// Time O(bytes), space O(bytes).
    void handleRedirect(ByteReader&);
    // Handle the attached message.
    // Time O(entries + T), space O(S) (including raw() and send()).
    void handleAttached(ByteReader&);
    /// Dials where the last Redirect said, as the same session.
    /// Follow the redirect.
    /// Time O(n), space O(bytes).
    void followRedirect();
    /// Gives up on a redirect: dials the server connect() was pointed at, and
    /// signs in again there.
    /// A Redirect that did not land: the player is told where it was sent and
    /// why it is back.
    /// Note the redirect failed.
    /// Time O(bytes + T), space O(bytes + S) (including addSystemMessage()).
    void noteRedirectFailed(const std::string& reason);
    // Return the home.
    // Time O(n), space O(bytes).
    void returnHome();
    /// A new socket is about to be dialled: bumps serverEpoch() and drops what
    /// was measured against the last one -- its round trips and any stats
    /// packet the panel has not taken yet.
    /// Start the server session.
    /// Time O(1), space O(1).
    void beginServerSession();
    // Handle the authentication result message.
    // Time O(n), space O(bytes).
    void handleAuthResult(ByteReader&);
    // Update the player's profile.
    // Time O(n + T), space O(kills + S).
    void handleProfile(ByteReader&);
    // Handle the profile delta message.
    // Time O(n^2 + T), space O(counts + bytes + S) (including readProfileSection() and apply()).
    void handleProfileDelta(ByteReader&);
    // Handle a request to join an accepted.
    // Time O(T), space O(S) (including readMapGrid() and installLocalCollision()).
    void handleJoinAccepted(ByteReader&);
    RiftView rift_;
    WaveView wave_;
    TrialProgressView trialProgress_;
    TrialView trial_;
    TrialRewardReceipt trialReward_;
    // Handle the realm change message.
    // Time O(T), space O(S) (including readMapGrid() and clientLog()).
    void handleRealmChange(ByteReader&, bool preserveView = false);
    // Handle the rift state message.
    // Time O(1), space O(1).
    void handleRiftState(ByteReader&);
    // Handle the wave state message.
    // Time O(groups), space O(groups) (amortized).
    void handleWaveState(ByteReader&);
    // Handle the trial progress message.
    // Time O(1), space O(1).
    void handleTrialProgress(ByteReader&);
    // Handle the trial state message.
    // Time O(1), space O(1).
    void handleTrialState(ByteReader&);
    // Handle the trial reward claimed message.
    // Time O(bytes), space O(bytes).
    void handleTrialRewardClaimed(ByteReader&);
    // Handle the maze info message.
    // Time O(cells), space O(cells).
    void handleMazeInfo(ByteReader&);
    // Add the incoming message to chat.
    // Time O(bytes + T), space O(bytes + S) (including pushChat() and markupPlainText()).
    void handleChat(ByteReader&);
    // Handle the chat deleted message.
    // Time O(items), space O(1).
    void handleChatDeleted(ByteReader&);
    /// The conversation already in progress when this account signed in, put
    /// ABOVE whatever the transcript holds: it is older than all of it.
    /// Handle the chat history message.
    /// Time O(items * bytes), space O(items + bytes) (amortized).
    void handleChatHistory(ByteReader&);
    // Handle the notice message.
    // Time O(T), space O(S) (including consume() and addSystemMessage()).
    void handleNotice(ByteReader&);
    /// Appends one line and trims the transcript to its cap. A non-zero
    /// `speakerNetId` also raises a bubble over that flower.
    /// Push the chat.
    /// Time O(bytes + items + T), space O(bytes + S) (amortized).
    void pushChat(net::ChatChannel, std::string author, std::string text,
                  std::uint32_t speakerNetId = 0, std::uint64_t messageId = 0);
    // Show the result of the player's death.
    // Time O(bytes), space O(bytes).
    void handleDied(ByteReader&);
    // Restore the player's state after revival.
    // Time O(bytes + T), space O(bytes + S) (including addSystemMessage()).
    void handleRevived(ByteReader&);
    // Handle the craft result message.
    // Time O(bytes), space O(bytes).
    void handleCraftResult(ByteReader&);
    // Handle the oracle result message.
    // Time O(bytes), space O(bytes).
    void handleOracleResult(ByteReader&);
    // Handle the trade result message.
    // Time O(bytes), space O(bytes).
    void handleTradeResult(ByteReader&);
    // Handle the titan forge result message.
    // Time O(bytes), space O(bytes).
    void handleTitanForgeResult(ByteReader&);
    // Handle the assemble result message.
    // Time O(bytes), space O(bytes).
    void handleAssembleResult(ByteReader&);
    // Handle the absorb result message.
    // Time O(bytes), space O(bytes).
    void handleAbsorbResult(ByteReader&);
    // Handle the request for the Titan holder.
    // Time O(bytes), space O(bytes) (expected).
    void handleTitanHolder(ByteReader&);
    // Handle the shop result message.
    // Time O(bytes), space O(bytes).
    void handleShopResult(ByteReader&);
    // Handle a request to change a password result.
    // Time O(bytes), space O(bytes).
    void handleChangePasswordResult(ByteReader&);
    // Handle a request to set a username result.
    // Time O(bytes), space O(bytes).
    void handleSetUsernameResult(ByteReader&);
    // Handle the request for the leaderboard.
    // Time O(rows + items * bytes), space O(rows + bytes + items) (amortized).
    void handleLeaderboard(ByteReader&);
    void handleWeeklyBoard(ByteReader&);
    // Handle the player profile view message.
    // Time O(n), space O(n) (amortized).
    void handlePlayerProfileView(ByteReader&);
    // Handle the mob damage board message.
    // Time O(items + mobs), space O(mobs) (amortized).
    void handleMobDamageBoard(ByteReader&);
    // Handle the checkpoints message.
    // Time O(entries + items * bytes), space O(entries + bytes + items) (amortized).
    void handleCheckpoints(ByteReader&);
    // Handle the request for the discovered areas.
    // Time O(items + keys), space O(keys + items) (expected, amortized).
    void handleDiscoveredAreas(ByteReader&);
    // Handle the area discovered message.
    // Time O(1), space O(1) (expected, amortized).
    void handleAreaDiscovered(ByteReader&);
    // Handle the request for the list of achievements.
    // Time O(items), space O(1).
    void handleAchievements(ByteReader&);
    // Handle the request for the notifications.
    // Time O(items * bytes), space O(items + bytes) (amortized).
    void handleNotifications(ByteReader&);
    /// Drop the old world and retry after a socket close or missed pings.
    void connectionLost(const std::string& reason);
    /// Schedules the next redial, lengthening the wait each time it is
    /// called without a handshake in between.
    /// Arm the reconnect.
    /// Time O(1), space O(1).
    void armReconnect();

    // Handle the squad update message.
    // Time O(members + items * bytes), space O(bytes + members) (amortized).
    void handleSquadUpdate(ByteReader&);
    // Handle the guild update message.
    // Time O(members + items * bytes), space O(bytes + members) (amortized).
    void handleGuildUpdate(ByteReader&);
    // Handle the guild invite received message.
    // Time O(bytes), space O(bytes).
    void handleGuildInviteReceived(ByteReader&);
    /// `arrivedMillis` is when the pong's bytes reached the page, on
    /// renderClockMillis() -- see onMessage.
    /// Update the round-trip time.
    /// Time O(entries), space O(1) (amortized).
    void handlePong(ByteReader&, double arrivedMillis);
    // Handle the debug stats message.
    // Time O(items * bytes), space O(bytes) (amortized).
    void handleDebugStats(ByteReader&);
    // Handle a server-initiated disconnect.
    // Time O(bytes), space O(bytes).
    void handleKick(ByteReader&);
    // Handle the session replaced message.
    // Time O(n), space O(bytes).
    void handleSessionReplaced(ByteReader&);
    // Handle confirmation that the player left the world.
    // Time O(n), space O(1).
    void handleLeftWorld();
    /// What leaving the world clears on this end, whichever side ended it.
    /// Forget the world.
    /// Time O(n), space O(1).
    void forgetWorld();
    // Handle the daily streak message.
    // Time O(bytes), space O(bytes).
    void handleDailyStreak(ByteReader&);
    // Handle the skin catalog message.
    // Time O(skins + items * bytes + T), space O(n + S) (including readCustomSkin() and rememberSkins()).
    void handleSkinCatalog(ByteReader&);
    // Handle the skin page message.
    // Time O(skins * bytes + T), space O(skins + S) (including readSkins() and rememberSkins()).
    void handleSkinPage(ByteReader&);
    // Handle the skins fetched message.
    // Time O(items + strings * bytes + T), space O(items + S) (including readSkins() and rememberSkins()).
    void handleSkinsFetched(ByteReader&);
    // Handle the guild map update message.
    // Time O(items + ids), space O(ids + items) (amortized).
    void handleGuildMapUpdate(ByteReader&);
    // Handle the friends update message.
    // Time O(entries * bytes + lines * blocked), space O(entries * bytes).
    void handleFriendsUpdate(ByteReader&);
    // Handle the squad invite received message.
    // Time O(bytes), space O(bytes).
    void handleSquadInviteReceived(ByteReader&);
    /// Puts each skin in skinCatalog_, over any copy of it there.
    /// Remember the skins.
    /// Time O(n^2), space O(strings + items + skins) (expected, amortized).
    void rememberSkins(std::vector<CustomSkin> skins);
    /// Asks for the skins on flowers in view that skinCatalog_ lacks. Run
    /// after every snapshot; an id is asked again only after
    /// kSkinRetryMillis, and never once the server said it is gone.
    /// Request the missing skins.
    /// Time O(n^3), space O(entities + bytes) (amortized).
    void requestMissingSkins();
    /// Whether `id` may be asked for at `now`, on those terms.
    /// Check whether the skin fetch is due.
    /// Time O(bytes), space O(1) (expected).
    bool skinFetchDue(const std::string& id, double now) const;
    // Send the skin fetch.
    // Time O(ids * bytes + frames), space O(bytes) (expected).
    void sendSkinFetch(const std::vector<std::string>& ids, double now);
    /// Drops the Browse listing and every skin asked for: a new connection
    /// answers none of the old one's requests.
    /// Forget the skin requests.
    /// Time O(strings), space O(1).
    void forgetSkinRequests();
    // Handle the skin published message.
    // Time O(skins * bytes + T), space O(S) (amortized).
    void handleSkinPublished(ByteReader&);
    // Handle the creation designs message.
    // Time O(items^2 + T), space O(items + S) (amortized).
    void handleCreationDesigns(ByteReader&);
    // Handle the skin deleted message.
    // Time O(skins * bytes), space O(1) (expected).
    void handleSkinDeleted(ByteReader&);
    // Handle the skin votes message.
    // Time O(items * bytes), space O(1).
    void handleSkinVotes(ByteReader&);
    // Handle the skin opinion message.
    // Time O(skins * bytes), space O(1) (expected).
    void handleSkinOpinion(ByteReader&);
    // Handle the admin database message.
    // Time O(n^2 + T), space O(n + S) (amortized).
    void handleAdminDb(ByteReader&);
    /// Starts an AdminDb request with its op and, for the document ops, the
    /// open document's scope and key.
    /// Start the admin database.
    /// Time O(bytes), space O(1).
    void beginAdminDb(ByteWriter&, net::AdminDbOp);
    // Handle the admin dashboard message.
    // Time O(stacks + players + rows * bytes), space O(bytes) (amortized).
    void handleAdminDashboard(ByteReader&);
    // Start the admin dashboard.
    // Time O(bytes), space O(1).
    void beginAdminDashboard(ByteWriter&, net::AdminDashboardOp);
    /// Wipes the dashboard's state and moves its generation (see
    /// AdminDashboardState::generation).
    /// Reset the admin dashboard.
    /// Time O(1), space O(1).
    void resetAdminDashboard();

    /// Rebuilds one realm's collision shapes from this client's own copy of
    /// its map, right after the wire's grid for that realm was installed.
    /// Called on the join and on every realm change, which are the only two
    /// messages that carry a map.
    /// Install the local collision.
    /// Time O(bytes + T), space O(bytes + S).
    void installLocalCollision(Realm realm);

    net::Dialer dialer_;
    Status status_ = Status::Offline;

    /// Where connect() was last pointed, so a drop can be redialled without
    /// the caller having to remember for it.
    std::string host_;
    std::uint16_t port_ = 0;
    /// The render clock at which the next redial is due, or 0 for none, and
    /// the delay that produced it.
    double retryAtMillis_ = 0;
    double retryDelayMillis_ = 0;
    /// How many handshakes this client has completed. The first is the
    /// ordinary connect; every one after it is a reconnection. A redirect's
    /// is neither: the session never stopped.
    int handshakes_ = 0;
    /// Where the last Redirect sent this socket (empty host and port 0: home),
    /// and the ticket to show there.
    std::string redirectHost_;
    std::uint16_t redirectPort_ = 0;
    std::string redirectTicket_;
    /// A Redirect to follow, or a failed one to give up on, once the dialer's
    /// poll has returned.
    bool redirectPending_ = false;
    bool homePending_ = false;
    /// Told that the game is signed in to somewhere else (a Redirect with no
    /// ticket): where, to dial once the dialer's poll has returned.
    std::string moveHomeHost_;
    std::uint16_t moveHomePort_ = 0;
    bool moveHomePending_ = false;
    /// Dialled by a Redirect and not yet let in: what is sent meanwhile waits.
    bool attaching_ = false;
    std::vector<std::vector<std::byte>> heldWhileAttaching_;
    std::string lastError_;

    WorldView view_;
    Terrain terrain_;
    /// Borrowed; see setWorldMaps(). Null is a client that collides against
    /// whole cells.
    const WorldMaps* worldMaps_ = nullptr;
    /// See adminArenaMap(). Boxed so this header need not define MapData.
    std::unique_ptr<MapData> adminArenaMap_;
    std::uint32_t adminArenaRevision_ = 0;
    Vec2 realmArrival_;
    bool realmChanged_ = false;
    bool teleported_ = false;
    Profile profile_;
    BoostView boost_;
    std::string sessionToken_;
    std::vector<ChatLine> chat_;
    std::uint64_t chatSeq_ = 0;
    /// Set once this account's backlog is in the transcript on this socket.
    /// An actual reconnect refreshes it to pick up missed deletions.
    bool chatBackfilled_ = false;
    std::string whisperPartner_;
    ChatBubbles chatBubbles_;
    DailyStreak dailyStreak_;

    bool marketRequested_ = false, marketOrders_ = false;
    bool pollCreatorRequested_ = false;
    bool adminHistoryRequested_ = false;
    double pollDeadlineMillis_ = 0;
    Json adminTools_ = Json::object();
    std::vector<CustomSkin> skinCatalog_;
    /// See takeChangedCreationDesigns.
    std::vector<ChangedDesign> creationDesignsChanged_;
    SkinBrowse skinBrowse_;
    /// Whether skinBrowse_ is a listing asked for on this connection.
    bool browseStarted_ = false;
    /// Names the listing a SkinPage belongs to; a reply to an older one is
    /// dropped.
    std::uint32_t browseToken_ = 0;
    double browseSentAtMillis_ = 0;
    double browseRetryAtMillis_ = 0;
    /// Skins asked for with FetchSkins and not yet held: when, by
    /// renderClockMillis(), or infinity for one the server said is gone.
    std::unordered_map<std::string, double> skinAskedAt_;
    std::string equippedSkinId_;
    bool skinAdmin_ = false;
    bool chatModerator_ = false;
    std::unordered_map<std::string, SkinVote> skinVotes_;
    std::unordered_set<std::string> favoriteSkins_;

    PlayerProfileView playerProfileView_;
    bool playerProfileRequested_ = false;
    std::vector<AchievementState> achievements_;
    std::vector<LeaderboardRow> leaderboard_;
    MobDamageBoardState mobDamageBoard_;
    CheckpointState checkpoints_;
    DiscoveredAreasState discoveredAreas_;
    std::vector<std::uint64_t> freshDiscoveries_;
    /// What setExploring last sent (-1 nothing since the join) and the realm
    /// it was sent in.
    int exploringSent_ = -1;
    /// What SetTitlePick last told this connection; unset until it has.
    std::optional<std::pair<std::string, bool>> titlePickSent_;
    int exploringSentRealm_ = -1;
    std::uint8_t mobDamageBoardPrefsSent_ = 3;
    bool leaderboardPending_ = false;
    WeeklyBoardState weeklyBoard_;
    bool weeklyBoardPending_ = false;
    std::uint32_t totalAccounts_ = 0;
    std::uint32_t dailyActiveUsers_ = 0;

    std::vector<NotificationEntry> notifications_;
    bool notificationsPending_ = false;
    bool notificationsMore_ = true;
    /// Whether the request in flight asked for an OLDER page. A page from the
    /// newest end replaces the feed; one from behind the oldest entry appends
    /// to it, and only the request knows which this is.
    bool notificationsPaging_ = false;
    std::uint32_t notificationsRevision_ = 0;

    SquadState squad_;
    GuildState guild_;
    FriendsState friends_;
    std::vector<std::uint32_t> guildmateIds_;
    GuildInvite guildInvite_;
    SquadInvite squadInvite_;
    CraftOutcome craftOutcome_;
    OracleOutcome oracleOutcome_;
    /// When, on this client's steady clock, the oracle wait the last profile
    /// reported runs out.
    double oracleReadyAtMillis_ = 0;
    TradeOutcome tradeOutcome_;
    /// The same for the trader's wait.
    double traderReadyAtMillis_ = 0;
    TitanForgeOutcome titanForgeOutcome_;
    AssembleOutcome assembleOutcome_;
    AbsorbOutcome absorbOutcome_;
    /// The titan's answers, by petal: who holds it at universal.
    struct TitanHolderAnswer {
        std::string name;
        /// When the petal can be forged again, on the wall clock.
        double readyAtMillis = 0;
    };
    std::unordered_map<std::uint16_t, TitanHolderAnswer> titanHolders_;
    ShopOutcome shopOutcome_;
    KillCoinOutcome killCoinOutcome_;
    PasswordOutcome passwordOutcome_;
    UsernameOutcome usernameOutcome_;
    SwitchOutcome switchOutcome_;
    AdminDbState adminDb_;
    AdminDashboardState adminDashboard_;
    AdminAnnouncement adminAnnouncement_;

    /// The last ten round trips and their mean. Ten is the reference's window.
    static constexpr std::size_t kPingSamples = 10;
    std::vector<double> pingHistory_;
    double averagePingMillis_ = 0;
    /// When the last ping left, to the fraction: the wire carries whole
    /// milliseconds, which is most of a loopback round trip.
    double pingSentMillis_ = 0;
    int unansweredPings_ = 0;

    /// Wire bytes since the last takeWireStats(), indexed by opcode. Two flat
    /// arrays rather than a map keyed by name: the counting happens on every
    /// frame of every message, and the names are only needed once a second
    /// when the overlay asks.
    std::array<std::uint32_t, 256> incomingBytes_{};
    std::array<std::uint32_t, 256> outgoingBytes_{};

    ServerDebugStats serverDebugStats_;
    bool serverDebugStatsFresh_ = false;
    std::uint32_t serverEpoch_ = 0;

    bool dead_ = false;
    std::string killerName_;
    /// See joinPending().
    bool joinPending_ = false;

    /// Chat is capped so a long session cannot grow without bound; the oldest
    /// lines scroll off, which is what the panel shows anyway. Super
    /// spawn/kill announcements are capped on their own, kMaxChatLines of
    /// them: a busy server says them faster than anybody talks, and a player
    /// who hides them would otherwise be left with a handful of the lines
    /// they CAN see, the rest pushed out by ones they cannot.
    static constexpr std::size_t kMaxChatLines = net::kChatLines;
    /// Drops the oldest lines past each cap, keeping the rest in order.
    /// Trim the chat.
    /// Time O(items + bytes), space O(items).
    void trimChat();
};

} // namespace flix
