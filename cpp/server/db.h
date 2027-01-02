#pragma once
// Keep inventory.json compatible with existing accounts. Store unknown
// fields in each record's extra object and write them back in the original
// order. If an existing file fails to parse, disable writes so the operator
// can recover it without losing the original data.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "server/admin_tiers.h"
#include "server/chat_moderation.h"
#include "server/crypto.h"
#include "shared/core/json.h"
#include "shared/game/absorb.h"
#include "shared/game/rarity.h"
#include "shared/game/skills.h"
#include "shared/game/skin_format.h"

namespace flix {

/// One item as the database stores it -- an inventory entry that has been
/// equipped, not the live petal entity. `type` is the old server's item
/// discriminator ("petal" for everything that is currently obtainable).
struct StoredItem {
    std::string type = "petal";
    Rarity rarity = Rarity::Common;
    /// Petal name WITHOUT the `petal_` prefix that inventory keys carry --
    /// "basic", "rose". The two spellings of the same petal is the old
    /// schema's one real wart, and it is load-bearing: changing either side
    /// orphans every stored loadout.
    std::string petalType;

    double health = 0;
    double maxHealth = 0;
    bool hasHealth = false;
    bool hasMaxHealth = false;

    /// Per-slot state this build does not model: cooldown timestamps, custom
    /// damage/size overrides, the per-instance arrays for clumped petals.
    Json extra = Json::object();

    // Read the saved item from JSON.
    // Time O(fields + bytes + T), space O(bytes + S) (including nested values).
    static StoredItem fromJson(const Json& value);
    // Convert the value to JSON.
    // Time O(bytes + keys * log fields), space O(bytes).
    Json toJson() const;
};

/// One checkpoint in an endless realm (shared/game/checkpoints.h).
struct SavedCheckpoint {
    /// The realm's id -- the manifest's `generated` value ("infinite") -- so a
    /// checkpoint never leads into another endless realm's coordinates.
    std::string map;
    double x = 0;
    double y = 0;
    /// GeneratedSection::key of the section it stands in, which is what the
    /// one-per-section rule compares. A key is a stable function of the zone
    /// and the biome, so it does not move between bakes or restarts.
    std::uint64_t section = 0;
    /// The area's name and difficulty when it was placed, for the list.
    std::string name;
    int difficulty = 0;
};

/// Everything an account owns. Keyed by userId, not by username, so renaming
/// an account never has to move its progress.
/// Where a flower was standing when its player dropped while it was alive,
/// so the next join puts them back there instead of at a door. By map ID, not
/// realm: realms are numbered by load order, which a new map can shift.
/// Empty map means nothing is held. Taken (and cleared) by the next spawn,
/// and forgotten once kLogoutSpotKeepMillis have gone by without one.
inline constexpr std::int64_t kLogoutSpotKeepMillis = 2 * 60 * 1000;

struct LogoutSpot {
    std::string map;
    double x = 0;
    double y = 0;
    /// Health as a fraction of max, so dropping out is not a free heal.
    double health = 1;
    /// When it was held (Database::nowMillis), stamped by setLogoutSpot.
    std::int64_t savedAtMillis = 0;
    // Check whether the control is held down.
    // Time O(1), space O(1).
    bool held() const { return !map.empty(); }
};

struct PlayerRecord {
    double totalXp = 0;
    double stars = 0; ///< see PlayerProgress::stars for why it is not an int
    double casinoChips = 0;
    /// Earned on Eternal and higher kills and spent at the Bounty Keeper.
    /// This balance lives on the account record alone.
    double killCoins = 0;
    /// Wall-clock deadline for the shop boost, including time spent offline.
    std::int64_t farmBoostUntilMillis = 0;
    double casinoReadyAt = 0; // UTC seconds; persists across relogs/restarts.
    int dailyStreak = 0;
    /// "YYYY-MM-DD" in UTC. A date string rather than a timestamp because the
    /// reward is per calendar day, and comparing days is what the rule is.
    std::string lastStreakDate;
    std::int64_t absorbDay = 0; ///< UTC day of the last successful Absorb.
    AbsorbUsage absorbUsage;
    AbsorbUsage absorbedOn(std::int64_t day) const {
        return day == absorbDay ? absorbUsage : AbsorbUsage{};
    }
    LogoutSpot logoutSpot;
    std::uint32_t renderFlags = 0;
    std::string equippedSkinId;
    /// This account's votes on other players' skins, by skin id; a skin it
    /// has not voted on has no entry. On the VOTER's row rather than the
    /// skin's: the catalogue is one cached blob in the file, and a vote that
    /// touched it would have the next save re-dump every skin (Database::Table).
    /// The tallies are derived from these (GameServer::skinTallies_). Stored
    /// as `skinVotes: {"id": 1 | -1}`, and only when there is one.
    std::map<std::string, SkinVote> skinVotes;
    /// Skin ids this account starred, oldest first, at most kMaxFavoriteSkins.
    /// Stored as `favoriteSkins` only when there is one.
    std::vector<std::string> favoriteSkins;
    /// The Infinite's checkpoints, in slot order, at most kMaxCheckpoints.
    /// Stored as `checkpoints` only when there is one; the section key is
    /// written as a hex string, since a JSON number cannot hold all 64 bits.
    std::vector<SavedCheckpoint> checkpoints;

    /// rarity name -> item type -> count. Left as JSON rather than mirrored
    /// into a typed map: it is genuinely a sparse dictionary over two open
    /// string domains, and a typed copy would only be a lossy one that drops
    /// keys it has no enum for.
    Json inventory = Json::object();
    /// mob type -> rarity name -> count.
    Json mobKills = Json::object();

    /// The talent tree. Stored as tiers only: the point balance is derived
    /// from the level, so there is nothing here that can disagree with it.
    SkillSet skills;

    /// One entry per loadout slot; an empty slot is a JSON null.
    std::vector<std::optional<StoredItem>> loadout;

    /// Saved loadouts, by loadoutPresetName ("K1".."L0"), each in `loadout`'s
    /// own shape. A preset never saved has no entry. Stored as `loadoutPresets`
    /// and only when there is at least one.
    std::map<std::string, std::vector<std::optional<StoredItem>>> loadoutPresets;
    /// The preset the account's own ring was last loaded from or saved to,
    /// -1 for none: the one an auto-saving switch writes the ring back into
    /// before it loads another. Stored as `activeLoadoutPreset` when set.
    int activeLoadoutPreset = -1;
    /// The talent tree saved with each preset, by the same name. A preset
    /// saved before talents were saved with it has no entry, and loading it
    /// leaves the tree alone. Stored as `loadoutPresetSkills` in `skills`'
    /// own shape, and only when there is at least one.
    std::map<std::string, SkillSet> loadoutPresetSkills;

    /// The maze's own progression track. XP earned inside the maze lands here
    /// and its talents are bought from here, so a maze run can neither inflate
    /// nor spend the outside level (src/server/playerManager.ts:231-245). The
    /// same JSON shape as `totalXP`/`skills`, under `mazeTotalXP`/`mazeSkills`.
    double mazeTotalXp = 0;
    SkillSet mazeSkills;
    /// Maze-tree branches this build does not know, round-tripped verbatim.
    /// The outside tree drops unknown branches -- a tier only means something
    /// to the code that applies it -- but files the TypeScript server wrote
    /// can hold maze talents this build does not model yet, and losing them
    /// would strip a player's maze build.
    Json mazeSkillsExtra = Json::object();

    /// Keys this build does not model, round-tripped verbatim (`mazeLoadout`,
    /// the reference's separately-authored maze preset).
    Json extra = Json::object();

    // Get the item count.
    // Time O(log fields + bytes), space O(bytes).
    int itemCount(Rarity rarity, const std::string& itemType) const;
    // Set the item count.
    // Time O(log fields + fields * bytes), space O(bytes).
    void setItemCount(Rarity rarity, const std::string& itemType, int count);
    /// Adds `delta` (may be negative). Counts clamp at zero and an entry that
    /// reaches zero is erased, so the inventory does not accumulate rubble.
    /// They clamp at kMaxStackCount too: what lands on a full stack is lost.
    /// Add the item.
    /// Time O(log fields + fields * bytes), space O(bytes).
    void addItem(Rarity rarity, const std::string& itemType, int delta);

    /// A stored count as a stack, whatever the file holds: 0 for anything that
    /// is not a positive number, kMaxStackCount for anything past it. The one
    /// way a count is read out of `inventory` -- a hand-edited 1e12 cast
    /// straight to int is undefined, and in practice a negative stack.
    /// Get the stack count.
    /// Time O(1), space O(1).
    static int stackCount(const Json& stored);

    // Get the kill count.
    // Time O(log fields + bytes), space O(bytes).
    int killCount(const std::string& mobType, Rarity rarity) const;
    // Record the kill.
    // Time O(bytes + log fields), space O(bytes).
    void recordKill(const std::string& mobType, Rarity rarity);

    /// Unspent talent points, from the level this record's XP buys.
    /// Get the talent points.
    /// Time O(tiers + items), space O(1).
    int talentPoints() const;
    /// The same, on the maze track.
    /// Get the maze talent points.
    /// Time O(tiers + items), space O(1).
    int mazeTalentPoints() const;

    /// The row's two big parts as its text writes them: the stored inventory
    /// (the bag with the worn petals added back), one rarity tier at a time,
    /// and the kill counts. A veteran's are tens of kilobytes, and a playing
    /// flower's row is rewritten for the journal on every tick its XP or
    /// stars move (GameServer::syncLiveProgress), and on every kill and
    /// pickup -- re-rendering all of it each time was most of the server
    /// tick's journal phase for one player farming. Kept only for rows that
    /// change that way (Database::setLiveProgress sets `keep`), and dropped
    /// whole by every mutable accessor (forgetRenderedParts), which is what
    /// can change them. Database::recordKill and Database::addItem drop only
    /// the part they change: the kill counts, or the one tier.
    /// Never copied: a copy can be changed in ways nothing here sees.
    struct RenderedParts {
        /// Rendered tiers by save key; a tier not here is rendered on use.
        std::vector<std::pair<std::string, std::string>> tiers;
        std::string mobKills;
        bool mobKillsValid = false;
        bool keep = false;
        // Initialize the rendered parts.
        // Time O(1), space O(1).
        RenderedParts() = default;
        // Initialize the rendered parts.
        // Time O(1), space O(1).
        RenderedParts(const RenderedParts&) {}
        // Assign a new rendered parts value.
        // Time O(bytes), space O(bytes).
        RenderedParts& operator=(const RenderedParts&) {
            forget();
            keep = false;
            return *this;
        }
        /// Whether anything is rendered at all.
        /// Check whether any entry matches.
        /// Time O(1), space O(1).
        bool any() const { return mobKillsValid || !tiers.empty(); }
        // Forget the rendered parts.
        // Time O(bytes), space O(bytes).
        void forget() {
            tiers = {};
            forgetMobKills();
        }
        // Forget the mob kills.
        // Time O(bytes), space O(bytes).
        void forgetMobKills() {
            mobKills = std::string();
            mobKillsValid = false;
        }
        // Forget the tier.
        // Time O(items * bytes + items * strings), space O(1).
        void forgetTier(const std::string& saveKey) {
            for (auto it = tiers.begin(); it != tiers.end(); ++it) {
                if (it->first == saveKey) {
                    tiers.erase(it);
                    return;
                }
            }
        }
        /// The rendered tier, or null when it has to be rendered.
        /// Look up the tier.
        /// Time O(strings), space O(1).
        const std::string* tier(const std::string& saveKey) const {
            for (const auto& [key, text] : tiers) {
                if (key == saveKey) return &text;
            }
            return nullptr;
        }
    };
    mutable RenderedParts rendered;
};

/// What Database::Table calls on a row handed out mutably: the cached parts of
/// its text that such a change could make stale. Nothing for most rows.
/// Forget the rendered parts.
/// Time O(1), space O(1).
template <class T>
void forgetRenderedParts(T&) {
}
// Forget the rendered parts.
// Time O(bytes), space O(bytes).
inline void forgetRenderedParts(PlayerRecord& record) {
    record.rendered.forget();
}

/// A registered account. `passwordHash` is a bcrypt string; see verifyPassword
/// for the one legacy case where it is not.
struct Account {
    std::string id;
    std::string username;
    std::string passwordHash;
    /// Set by an ancient import that stored passwords in the clear. Advisory
    /// only -- the stored value's shape decides how it is checked.
    bool isPlainText = false;
    bool admin = false;
    /// How much of the console `admin` reaches (server/admin_tiers.h). Read
    /// only while `admin` is set. An absent field is tier 1, which every admin
    /// from before tiers is; one that is there but is not a tier reads as the
    /// bottom one, so a typo in the file never hands out more than it meant.
    /// kOwnerAdminTier for the server owner, which the file says as
    /// `"owner": true` instead (accountFromJson).
    int adminTier = kTopAdminTier;
    /// Barred from every admin power by an admin of a higher tier (`/admin
    /// ban_admin`) until one lifts it. The account stays an admin -- its tier,
    /// its locked password -- but no session of it holds the console.
    bool adminBanned = false;
    std::int64_t adminBannedAtMillis = 0;
    std::string adminBannedBy;
    /// Whether a session signed into this account holds admin powers: the
    /// flag, less a ban.
    /// Check whether the admin is active.
    /// Time O(1), space O(1).
    bool adminActive() const { return admin && !adminBanned; }
    /// Wall-clock millis of the last successful authentication. Drives the
    /// daily-active count, so it must survive restarts: wall clock, not the
    /// server's monotonic tick clock.
    std::int64_t lastActiveAtMillis = 0;

    bool muted = false;
    std::int64_t mutedAtMillis = 0;
    std::string mutedBy;
    /// Wall-clock millis a timed mute (`/mod mute <name> 10m`) lifts itself at.
    /// Zero for one that stands until somebody unmutes them.
    std::int64_t mutedUntilMillis = 0;
    /// Whether a timed mute has run out.
    /// Time O(1), space O(1).
    bool muteExpired(std::int64_t now) const {
        return muted && mutedUntilMillis != 0 && now >= mutedUntilMillis;
    }

    /// Barred from the game by an admin (`/admin ban`, or Ban on the profile
    /// card) until one lifts it: no login and no saved session gets in. Not
    /// `adminBanned`, which only takes an admin's powers.
    bool banned = false;
    std::int64_t bannedAtMillis = 0;
    std::string bannedBy;

    /// One mute or unmute of this account, as `muteHistory` keeps it.
    struct MuteEvent {
        std::int64_t atMillis = 0;
        /// True for a mute, false for an unmute.
        bool muted = true;
        /// The account that did it, by name as it was then and by id. The id is
        /// empty only for one made without an account behind it.
        std::string by;
        std::string byId;
        /// What they acted as: "the server owner", "tier 2", "tier 3, lent by
        /// X" for a temporary grant, or "chat moderator".
        std::string standing;
        /// Lifted by `unmute_all` rather than one by one.
        bool all = false;
        /// How long a timed mute was given, or zero.
        std::int64_t forMillis = 0;
    };
    /// Every mute and unmute of this account, oldest first, the newest
    /// kMuteHistoryKept of them. `mutedBy` says who muted it last; this says
    /// who muted and unmuted it, and when. Read only by tier 1 and the owner
    /// (`/admin mute_history`); the database editor neither shows nor changes
    /// it (server/admin_db.cpp), so it is a record nobody in game rewrites.
    std::vector<MuteEvent> muteHistory;
    static constexpr std::size_t kMuteHistoryKept = 50;
    // Note the mute.
    // Time O(entries), space O(1) (amortized).
    void noteMute(MuteEvent event) {
        muteHistory.push_back(std::move(event));
        if (muteHistory.size() > kMuteHistoryKept) {
            muteHistory.erase(muteHistory.begin(),
                              muteHistory.end() - static_cast<std::ptrdiff_t>(kMuteHistoryKept));
        }
    }

    /// A chat moderator: mutes and unmutes players and edits the chat
    /// filter's terms (`/mod`), and nothing else of the console. Given and
    /// taken by a full admin (`/admin grant_mod`, `revoke_mod`), by account,
    /// and held here, on the server -- never read off anything a player
    /// chose. Not an admin power, so an admin ban leaves it where it is.
    bool chatModerator = false;
    std::string chatModeratorBy;

    /// Wall-clock millis the account was created. Zero on accounts that predate
    /// the field. Wall clock, not the tick clock: it is compared against a
    /// 24-hour window across restarts.
    std::int64_t createdAtMillis = 0;
    /// Salted hash of the address that created the account -- see
    /// Database::accountAddressHash. Never the address itself: this file is
    /// backed up and read by operators, and a rolling count is all the abuse
    /// limit needs. Empty when the creator could not be identified.
    std::string createdFromHash;

    /// Made by Database::createGuest: the server named it, and its owner may
    /// still pick a name of their own, once (Database::renameUser clears it).
    /// Server-held, never inferred from the name -- a registered account can
    /// be called `User12345678` too. Stored as `guest` only while true.
    bool guest = false;
    /// False while the account's password is one its owner was never told --
    /// a guest's random one -- so the session token is the only way in and a
    /// password change has no current password to ask for. Stored as
    /// `passwordChosen: false` only while false: every account that predates
    /// the field was registered with a password somebody typed.
    bool passwordChosen = true;
    /// The owner's choice to keep its card from other players: `/profile`
    /// of this account answers anyone else -- an admin aside -- that it is
    /// private (ClientMessage::SetProfileHidden). Stored as `profileHidden`
    /// only while true.
    bool profileHidden = false;
    /// The owner's choice to let other players' `/profile` show its saved
    /// loadouts (ClientMessage::SetProfileShowsBuilds). Off until chosen;
    /// stored as `profileShowsBuilds` only while true.
    bool profileShowsBuilds = false;

    Json extra = Json::object();
};

/// What one authentication's daily-login award came to.
///
/// The rule is the browser build's: the first login of each UTC day pays
/// `((streak - 1) % 5) + 1` stars, a missed day resets the streak to 1, and the
/// two timestamps are what the title screen's streak card counts down to.
struct DailyStreakResult {
    int starsAwarded = 0;
    int streak = 0;
    /// True when THIS call is the one that claimed today.
    bool newDay = false;
    /// Today, as UTC days since the epoch: what the day's petal is seeded by
    /// (shared/game/daily_reward.h), so a second claim cannot draw a second one.
    std::int64_t day = 0;
    /// Unix millis when the next claim window opens: the next UTC midnight if
    /// today is already claimed, otherwise now.
    std::int64_t nextClaimAtMillis = 0;
    /// Unix millis when an unclaimed streak lapses -- the end of the day after
    /// the next claim window.
    std::int64_t streakExpiresAtMillis = 0;
};

enum class CreateStatus : std::uint8_t {
    Ok = 0,
    UsernameInvalid,
    UsernameTaken,
    PasswordInvalid,
    /// Could not allocate an account id. Not reachable in practice; a
    /// distinct status because silently aliasing two accounts onto one id
    /// would be far worse than refusing the registration.
    ServerError,
};

struct CreateResult {
    CreateStatus status = CreateStatus::Ok;
    /// Valid only when status is Ok. Stable: accounts live in a node-based
    /// map, so later insertions never move this.
    Account* account = nullptr;
    /// Player-facing explanation for a rejection.
    std::string reason;

    // Check whether the operation succeeded.
    // Time O(1), space O(1).
    bool ok() const { return status == CreateStatus::Ok; }
};

class Database {
  public:
    /// One logged-in client. Nested rather than `flix::Session`, which is the
    /// per-connection state in server/session.h -- a socket and a credential
    /// are different things and both deserve the obvious name in their own
    /// scope.
    ///
    /// The raw token exists exactly twice: in the reply to the client, and in
    /// that client's local storage. Only its SHA-256 is stored here, so a
    /// leaked database hands out no live sessions.
    struct Session {
        std::string tokenHash;
        std::string userId;
        std::string username;
        std::int64_t createdAtMillis = 0;
        std::int64_t expiresAtMillis = 0;
    };

    /// A dictionary that remembers insertion order.
    ///
    /// The database is a file people read and back up; rebuilding it from an
    /// unordered_map would reshuffle every key on the first save and make the
    /// diff between two backups useless. Order lives in a side vector, so
    /// lookup stays O(1) and only the rare erase pays for it.
    ///
    /// Each row also keeps the compact JSON it was last written as. The two
    /// MUTABLE accessors, find() and insert(), are the only ways to change a
    /// row and both drop that text, so a save re-serialises only the rows
    /// somebody could have touched since the last one -- a handful of online
    /// players rather than every account ever made. Serialising all of them
    /// was a 300 ms tick on prod every thirty seconds. The rule this rests on:
    /// nobody holds a mutable pointer ACROSS a save. Every caller takes one,
    /// changes the row and lets it go; a loop that only reads should go
    /// through std::as_const so it does not invalidate what it looks at.
    template <class T>
    class Table {
      public:
        // Loading a snapshot never changes a row from the journal's perspective.
        void reserve(std::size_t n) {
            order_.reserve(n);
            byKey_.reserve(n);
        }
        T& loadRow(const std::string& key) {
            const auto [it, inserted] = byKey_.try_emplace(key);
            if (inserted) order_.push_back(key);
            return it->second.value;
        }

        // Find the matching entry in the table.
        // Time O(1), space O(1).
        T* find(const std::string& key) {
            T* value = findKeepingParts(key);
            if (value != nullptr) forgetRenderedParts(*value);
            return value;
        }
        /// find() for a change the caller knows leaves the parts of the text
        /// the value keeps rendered (forgetRenderedParts) as they were: the
        /// row is still rewritten, and still touched, but from those.
        /// Find the keeping parts.
        /// Time O(1), space O(1).
        T* findKeepingParts(const std::string& key) {
            auto it = byKey_.find(key);
            if (it == byKey_.end()) return nullptr;
            thaw(it->first, it->second);
            it->second.cached = false;
            ++it->second.version;
            ++edits_;
            touch(it->first, it->second);
            return &it->second.value;
        }
        // Find the matching entry in the table.
        // Time O(1), space O(1).
        const T* find(const std::string& key) const {
            auto it = byKey_.find(key);
            if (it == byKey_.end()) return nullptr;
            thaw(it->first, it->second);
            return &it->second.value;
        }
        /// findKeepingParts for a change the CALLER puts in the journal, as a
        /// patch on the row rather than the whole row (Database::RowPatch):
        /// the text is dropped and the version moves, so a save and a copy
        /// both see it, but the row is not listed for takeTouched.
        /// Find the patching.
        /// Time O(1), space O(1).
        T* findPatching(const std::string& key) {
            auto it = byKey_.find(key);
            if (it == byKey_.end()) return nullptr;
            thaw(it->first, it->second);
            it->second.cached = false;
            ++it->second.version;
            ++edits_;
            return &it->second.value;
        }
        /// Whether the row is listed for the next takeTouched.
        /// Check whether the table is touched.
        /// Time O(1), space O(1).
        bool isTouched(const std::string& key) const {
            auto it = byKey_.find(key);
            return it != byKey_.end() && it->second.touched;
        }
        // Get the insert.
        // Time O(1), space O(1) (amortized).
        T& insert(const std::string& key) {
            auto it = byKey_.find(key);
            if (it == byKey_.end()) {
                order_.push_back(key);
                it = byKey_.try_emplace(key).first;
            }
            thaw(it->first, it->second);
            it->second.cached = false;
            ++it->second.version;
            ++edits_;
            touch(it->first, it->second);
            forgetRenderedParts(it->second.value);
            return it->second.value;
        }
        /// Files `text` -- a row as text() writes one -- under `key`. Parsed
        /// when something first asks for the row and not before: a sharded
        /// game's gateway is sent a playing flower's row many times between
        /// two reads of it, and only ever writes most of them to the journal.
        /// `touched` false leaves the journal unaware of it.
        /// Insert the text.
        /// Time O(1), space O(1) (amortized).
        void insertText(const std::string& key, std::string text, bool touched = true) {
            const auto [it, inserted] = byKey_.try_emplace(key);
            if (inserted) order_.push_back(key);
            it->second.text = std::move(text);
            it->second.cached = true;
            it->second.frozen = true;
            if (touched) touch(it->first, it->second);
        }
        /// How insertText's rows are read back. Set before the first one.
        /// Register a parser for the stored values.
        /// Time O(1), space O(1).
        void parseWith(std::function<T(const std::string& text, const std::string& key)> parse) {
            parse_ = std::move(parse);
        }
        /// Counts the times the row was handed out mutably: two equal readings
        /// are a row nobody here could have changed between them.
        /// Get the current version.
        /// Time O(1), space O(1).
        std::uint64_t version(const std::string& key) const {
            auto it = byKey_.find(key);
            return it == byKey_.end() ? 0 : it->second.version;
        }
        /// Every row's version, summed: unchanged, no row's has moved.
        /// Get the edits.
        /// Time O(1), space O(1).
        std::uint64_t edits() const { return edits_; }
        /// Every row changed since the last call, once each, as its text --
        /// takeTouched without the assembling, for the rows that still exist.
        /// Drain the touched.
        /// Time O(keys + T), space O(S).
        template <class ToText, class Fn>
        void drainTouched(const ToText& toText, const Fn& fn) {
            std::vector<std::string> keys;
            keys.swap(touched_);
            for (const std::string& key : keys) {
                auto it = byKey_.find(key);
                if (it == byKey_.end() || !it->second.touched) continue;
                it->second.touched = false;
                fn(key, cachedText(it->second, toText));
            }
        }
        // Check whether the table contains the requested value.
        // Time O(1), space O(1).
        bool contains(const std::string& key) const { return byKey_.count(key) != 0; }
        /// The keys takeTouched will write; one may repeat.
        /// Get the touched keys.
        /// Time O(1), space O(1).
        const std::vector<std::string>& touchedKeys() const { return touched_; }
        /// Removes the row without the journal hearing of it.
        /// Forget the table.
        /// Time O(items * bytes + items * strings), space O(bytes).
        void forget(const std::string& key) {
            if (byKey_.erase(key) == 0) return;
            for (std::size_t i = 0; i < order_.size(); ++i) {
                if (order_[i] != key) continue;
                order_.erase(order_.begin() + static_cast<long>(i));
                if (cursor_ != nullptr && i < *cursor_) --*cursor_;
                break;
            }
        }
        /// The row as compact JSON, re-serialised with `toText` only when it
        /// was handed out mutably since the last call. `key` must exist.
        /// Get the text.
        /// Time O(1), space O(1).
        template <class ToText>
        const std::string& text(const std::string& key, const ToText& toText) const {
            return cachedText(byKey_.find(key)->second, toText);
        }
        template <class ToText>
        const std::string* findText(const std::string& key, const ToText& toText) const {
            const auto it = byKey_.find(key);
            return it == byKey_.end() ? nullptr : &cachedText(it->second, toText);
        }
        /// Files the row under `to` instead, in the same place in the order,
        /// keeping its value. False when `from` is absent or `to` is taken.
        /// Rebuild the keys for the table.
        /// Time O(strings * bytes), space O(bytes) (amortized).
        bool rekey(const std::string& from, const std::string& to) {
            if (from == to) return byKey_.count(from) != 0;
            auto it = byKey_.find(from);
            if (it == byKey_.end() || byKey_.count(to) != 0) return false;
            Row row = std::move(it->second);
            row.cached = false;
            row.touched = false;
            byKey_.erase(it);
            touched_.push_back(from);
            auto moved = byKey_.emplace(to, std::move(row)).first;
            touch(moved->first, moved->second);
            for (std::string& key : order_) {
                if (key == from) {
                    key = to;
                    break;
                }
            }
            return true;
        }
        // Erase the table.
        // Time O(items * bytes + items * strings), space O(bytes) (amortized).
        bool erase(const std::string& key) {
            if (byKey_.erase(key) == 0) return false;
            touched_.push_back(key);
            for (std::size_t i = 0; i < order_.size(); ++i) {
                if (order_[i] == key) {
                    order_.erase(order_.begin() + static_cast<long>(i));
                    // A save walking the table by index must not skip the row
                    // that slid into the erased one's place.
                    if (cursor_ != nullptr && i < *cursor_) --*cursor_;
                    break;
                }
            }
            return true;
        }
        // Compact the file order once, even when thousands of sessions have
        // expired together. Keep a save's cursor on the same next surviving key.
        template <class Predicate>
        int eraseIf(const Predicate& remove) {
            const std::size_t cursor = cursor_ ? *cursor_ : 0;
            std::size_t kept = 0;
            for (std::size_t i = 0; i < order_.size(); ++i) {
                auto it = byKey_.find(order_[i]);
                thaw(it->first, it->second);
                if (remove(std::as_const(it->second.value))) {
                    touched_.push_back(order_[i]);
                    byKey_.erase(it);
                    if (i < cursor) --*cursor_;
                } else {
                    if (kept != i) order_[kept] = std::move(order_[i]);
                    ++kept;
                }
            }
            const int erased = static_cast<int>(order_.size() - kept);
            order_.resize(kept);
            return erased;
        }
        /// Registers the index a save spread over several ticks is walking
        /// keys() with (null to stop), so an erase ahead of it moves it back.
        /// Inserts append and renames keep their place, so neither moves it.
        /// Watch the cursor.
        /// Time O(1), space O(1).
        void watchCursor(std::size_t* cursor) { cursor_ = cursor; }
        // Get the keys.
        // Time O(1), space O(1).
        const std::vector<std::string>& keys() const { return order_; }
        // Get the size of the table.
        // Time O(1), space O(1).
        std::size_t size() const { return byKey_.size(); }
        // Clear the table.
        // Time O(strings), space O(1).
        void clear() {
            order_.clear();
            byKey_.clear();
            touched_.clear();
            cursor_ = nullptr;
        }

        /// Whether any row was handed out mutably, inserted, renamed or erased
        /// since the last takeTouched(). The journal's question, asked before
        /// every write to a client, so it must stay this cheap.
        /// Check any touched.
        /// Time O(1), space O(1).
        bool anyTouched() const { return !touched_.empty(); }
        /// Appends `"key":<row text>` (or `"key":null` for a row that no longer
        /// exists) to `out` for every row touched since the last call, once
        /// each, comma-separated, and forgets them. The text is the same cached
        /// text a save uses, so a row the journal has written costs the next
        /// save nothing.
        /// Take the touched.
        /// Time O(strings * bytes), space O(bytes) (expected).
        template <class ToText>
        void takeTouched(std::string& out, const ToText& toText) {
            bool first = true;
            for (const std::string& key : touched_) {
                auto it = byKey_.find(key);
                if (it != byKey_.end()) {
                    // Already written in this batch: a row touched twice, or
                    // erased and inserted again, is written once, as it is now.
                    if (!it->second.touched) continue;
                    it->second.touched = false;
                } else if (!erasedWritten_.insert(key).second) {
                    continue;
                }
                if (!first) out += ',';
                first = false;
                jsonEscapeTo(out, key);
                out += ':';
                if (it != byKey_.end())
                    out += cachedText(it->second, toText);
                else
                    out += "null";
            }
            touched_.clear();
            erasedWritten_.clear();
        }
        /// Forgets what changed without writing it: what load() does once the
        /// tables hold exactly what is on disk.
        /// Forget the touched.
        /// Time O(strings), space O(1).
        void forgetTouched() {
            for (const std::string& key : touched_) {
                auto it = byKey_.find(key);
                if (it != byKey_.end()) it->second.touched = false;
            }
            touched_.clear();
        }

      private:
        struct Row {
            mutable T value{};
            mutable std::string text;
            mutable bool cached = false;
            /// `text` is the row and `value` is stale: see insertText.
            mutable bool frozen = false;
            std::uint64_t version = 0;
            /// Listed in touched_ and not yet written to the journal.
            bool touched = false;
        };
        template <class ToText>
        static const std::string& cachedText(const Row& row, const ToText& toText) {
            if (!row.cached) {
                row.text = toText(row.value);
                row.cached = true;
            }
            return row.text;
        }
        // Build the thaw.
        // Time O(1), space O(1).
        void thaw(const std::string& key, const Row& row) const {
            if (!row.frozen) return;
            row.value = parse_(row.text, key);
            row.frozen = false;
        }
        // Touch the table.
        // Time O(1), space O(1) (amortized).
        void touch(const std::string& key, Row& row) {
            if (row.touched) return;
            row.touched = true;
            touched_.push_back(key);
        }
        std::vector<std::string> order_;
        std::unordered_map<std::string, Row> byKey_;
        std::size_t* cursor_ = nullptr;
        std::uint64_t edits_ = 0;
        std::function<T(const std::string&, const std::string&)> parse_;
        /// Keys changed since the journal last wrote this table, in the order
        /// they were first changed; a key may repeat (see takeTouched).
        std::vector<std::string> touched_;
        /// Scratch for takeTouched: absent keys already written as null.
        std::unordered_set<std::string> erasedWritten_;
    };

    /// Wall-clock source, in Unix milliseconds. Overridable so a test can age
    /// a 30-day session TTL without waiting 30 days; production never sets it.
    using ClockFn = std::int64_t (*)();

    /// Sessions live 30 days. Long enough that a player is not re-typing a
    /// password every week, short enough that an abandoned machine stops
    /// being a way in.
    static constexpr std::int64_t kSessionTtlMillis = 30LL * 24 * 60 * 60 * 1000;

    /// At most one disk write per this interval. A save serialises the whole
    /// database, and at a few megabytes that is not something to do on every
    /// petal pickup.
    static constexpr std::int64_t kMinWriteIntervalMillis = 2000;

    // Initialize the database.
    // Time O(1), space O(1).
    Database() = default;
    // Release resources held by the database.
    // Time O(T), space O(S) (including save() and flushJournal()).
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    /// Reads `path`. A missing file is not an error -- it is a first run, and
    /// the empty database that results is marked dirty so the file appears on
    /// the first save. A file that exists but cannot be read or parsed IS an
    /// error, and latches loadFailed() so no save can ever overwrite it.
    /// Load the database and replay pending changes.
    /// Time O(bytes + users * log users + T), space O(bytes + records + S).
    /// Including parsing and journal replay.
    bool load(const std::string& path, std::string& errorOut);

    /// Writes now, atomically: staged to `path + ".tmp"`, size-verified, then
    /// renamed over the original. A crash at any point leaves the previous
    /// good file intact. Returns false without touching the live file if
    /// anything went wrong, and leaves the database dirty so the change is
    /// retried rather than lost. A successful save starts a new journal (see
    /// below): everything the old one held is in the file now.
    /// Save the database.
    /// Time O(rows + bytes + T), space O(largestChunk + cacheGrowth + S).
    /// Including row formatting and I/O.
    bool save();

    // -- saving without stopping the world -------------------------------------
    //
    // save() does all of it at once: fourteen megabytes assembled, written,
    // synced and renamed inside one tick, which on the prod box is a tick of
    // a few hundred milliseconds every thirty seconds. The periodic save is
    // this instead. The text is assembled a slice at a time (rows read as
    // they stand when the slice reaches them) and appended to the staging
    // file as it goes; the disk sync runs on Node's thread pool; only the
    // rename is on the tick.
    //
    // Rows read at different moments are not one instant's state, and do not
    // need to be: the save starts a new journal (`<journal>.next`, named in
    // the new file) at its first slice, and every line written from then on
    // goes to BOTH journals. Replaying the new journal over the new file ends
    // on each row's last journalled state whatever moment the file caught it
    // at; until the rename lands the old file and old journal are complete on
    // their own. load() finishes a rotation a restart interrupted.

    enum class SaveProgress { Idle, Running, Saved, Failed };
    /// Starts one, after flushing the journal. False when one is already
    /// running, or the database cannot be saved, or the new journal could
    /// not be created.
    /// Prepare an incremental database save.
    /// Time O(sections + keyBytes), space O(sections + keyBytes).
    bool beginBackgroundSave();
    /// Does at most about `budgetMillis` of it. Saved/Failed are reported by
    /// the call that finished it; Idle when none is running.
    /// Advance the pending database save.
    /// Time O(bytes + T), space O(bytes + S).
    SaveProgress serviceBackgroundSave(double budgetMillis);
    // Check the background save running.
    // Time O(1), space O(1).
    bool backgroundSaveRunning() const { return save_ != nullptr; }
    /// Drops a running one, leaving the file and journal as they were. save()
    /// does this first: a whole save supersedes a partial one.
    /// Abandon the background save.
    /// Time O(bytes), space O(bytes).
    void abandonBackgroundSave();
    /// Why the last background save failed.
    /// Get the background save error.
    /// Time O(1), space O(1).
    const std::string& backgroundSaveError() const { return saveError_; }

    // -- the journal ----------------------------------------------------------
    //
    // The file above is a snapshot, written every thirty seconds; between two
    // of them every change lives in memory only, and a process that dies --
    // the OOM killer, a crash, pm2 giving up on a slow stop -- takes the last
    // half minute of every player's progress with it. The journal closes that.
    //
    // `<path>.journal` is one line per batch of changes: a header naming the
    // snapshot it follows (the snapshot carries the same id under "journal"),
    // then `{"players":{id:row|null},"users":..,"sessions":..,"tables":..}`
    // lines, each the WHOLE current text of every row changed since the line
    // before (null = erased). Whole rows rather than edits, so a line needs
    // nothing but the rows it names and replaying any prefix of the file in
    // order leaves every row as it was when the last of those lines was
    // written. load() replays it onto the snapshot; a torn last line -- the
    // process killed mid-write -- is dropped, and by construction nobody was
    // told about what it held (see flushJournal).
    //
    // The write is a plain append that has returned before anything is sent:
    // once write(2) returns the bytes are the kernel's, and no death of this
    // process can take them back. syncJournal adds fdatasync on a timer for a
    // death of the MACHINE, which is the one case a page cache does not cover.

    /// Appends one line holding every row changed since the last call, if
    /// any changed. The game server calls it before ANY byte leaves for a
    /// client (net::Listener::beforeWrite), which is what makes "a player saw
    /// it" imply "it is on disk". False when the write failed; the changes
    /// are kept and retried, and wantsSaveNow() turns true.
    /// Write pending changes to the journal.
    /// Time O(changes + bytes + T), space O(bytes + S) (including serialization).
    bool flushJournal();
    /// Whether a flushJournal() would write anything. O(1).
    /// Check whether the journal is pending.
    /// Time O(1), space O(1).
    bool journalPending() const;
    /// fdatasync()s the journal when something was appended since the last
    /// sync and kJournalSyncMillis have passed. Real on Node too, where the
    /// filesystem layer's own fsync is a no-op.
    /// Synchronize the journal.
    /// Time O(bytes), space O(bytes).
    void syncJournal(std::int64_t nowMillis);
    /// True when a full save should happen now rather than at the next
    /// interval: the journal outgrew kJournalSaveBytes, or it cannot be
    /// written and a snapshot is the only durable place left.
    /// Check the wants save now.
    /// Time O(1), space O(1).
    bool wantsSaveNow() const;

    static constexpr std::int64_t kJournalSyncMillis = 1000;
    static constexpr std::uint64_t kJournalSaveBytes = 24ull << 20;

    // Get the journal path.
    // Time O(bytes), space O(bytes).
    std::string journalPath() const { return path_ + ".journal"; }
    // Get the journal bytes.
    // Time O(1), space O(1).
    std::uint64_t journalBytes() const { return journalBytes_; }
    /// How many journal lines the last load() replayed onto the snapshot.
    /// Get the journal lines replayed.
    /// Time O(1), space O(1).
    int journalLinesReplayed() const { return journalLinesReplayed_; }
    /// Set by load() when the journal could not be used as it was (another
    /// snapshot's, damaged mid-file); says what was done with it.
    /// Get the journal note.
    /// Time O(1), space O(1).
    const std::string& journalNote() const { return journalNote_; }

    /// The per-tick pump. Writes only when something changed and the rate
    /// limit allows it; because dirty state is only cleared by a successful
    /// write, the last change in a burst is always written eventually.
    /// `nowMillis` must come from one monotonic clock across all calls.
    /// Check the maybe save.
    /// Time O(T), space O(S) (including save()).
    bool maybeSave(std::int64_t nowMillis);

    // Mark the database as changed.
    // Time O(1), space O(1).
    void markDirty() { dirty_ = true; }
    bool snapshotDue() const { return dirty_ || journalPending() || wantsSaveNow(); }

    /// True when the file on disk could not be understood. Every save is
    /// refused while this holds.
    /// Load the failed.
    /// Time O(1), space O(1).
    bool loadFailed() const { return loadFailed_; }

    // -- sharding (cpp/docs/ARCHITECTURE.md, "Sharding") ---------------------
    //
    // The gateway holds the one database. A server that simulates biomes holds
    // none: only the rows lent to it, in memory, and everything it changes
    // goes back over the link (openReplica) ahead of any byte that shows it.

    /// Opens an empty in-memory database that never touches a disk.
    /// Open the replica.
    /// Time O(T), space O(S) (including reset()).
    void openReplica();
    // Check whether this database is a replica.
    // Time O(1), space O(1).
    bool replica() const { return replica_; }
    /// Files a progress row as its text. `touched` is whether the journal --
    /// on a replica, the link -- is to hear of it.
    /// Store the progress text.
    /// Time O(1), space O(1).
    void putProgressText(const std::string& userId, std::string text, bool touched);
    /// The row's text, or empty when there is none.
    /// Format the progress text.
    /// Time O(bytes), space O(bytes).
    std::string progressText(const std::string& userId) const;
    // Get the progress version.
    // Time O(1), space O(1).
    std::uint64_t progressVersion(const std::string& userId) const { return players_.version(userId); }
    // Get the progress edits.
    // Time O(1), space O(1).
    std::uint64_t progressEdits() const { return players_.edits(); }
    // Forget the progress.
    // Time O(T), space O(S) (including forget()).
    void forgetProgress(const std::string& userId) { players_.forget(userId); }
    /// Files an account row, or replaces the one it has. Replicas only: the
    /// password hash is not sent to one.
    /// Store the account.
    /// Time O(bytes + T), space O(bytes + S) (including forgetAccount()).
    void putAccount(const Account& account);
    // Forget the account.
    // Time O(bytes + T), space O(bytes + S) (including forget()).
    void forgetAccount(const std::string& userId);
    /// A whole unmodelled table, from its text.
    /// Store the table.
    /// Time O(bytes + log fields + T), space O(S) (including touchTop() and reloadChatTerms()).
    void putTable(const std::string& key, Json value, bool touched);
    /// What changed since the last call, on a replica: every progress row,
    /// then every unmodelled table. Nothing else a replica holds is its own.
    /// Drain the replica.
    /// Time O(keys * log fields + T), space O(S).
    void
    drainReplica(const std::function<void(const std::string& userId, const std::string& text)>& row,
                 const std::function<void(const std::string& key, const std::string& text)>& table);
    /// The four places a row can be, as copied to another server.
    enum class Part : std::uint8_t { Players = 0, Users, Sessions, Tables };
    /// Called whenever a journal line is taken, for each row in it.
    std::function<void(Part part, const std::string& key)> onRowWritten;
    /// Every row there is, unmodelled tables included, in file order.
    /// Visit every row.
    /// Time O(keys + sessions), space O(sessions + keys) (amortized).
    std::vector<std::pair<Part, std::string>> everyRow() const;
    /// A row's text as a save would write it. False when there is no such row.
    /// Format the row text.
    /// Time O(bytes + nodes * log fields), space O(bytes + depth) (expected).
    bool rowText(Part part, const std::string& key, std::string& out) const;
    /// Borrow for immediate serialization only, before another database change.
    const std::string* rowTextView(Part part, const std::string& key) const;

    /// A COPY of another server's database, kept as text and never parsed:
    /// rows go in with putRow, and once copyComplete has been called it is
    /// saved to `path` and journalled exactly as any database is, so the file
    /// is one load() reads. Until then nothing at `path` is touched, and the
    /// last copy kept there stays good.
    /// Open the copy.
    /// Time O(T), space O(S) (including reset()).
    void openCopy();
    // Store the row.
    // Time O(log fields + bytes + items), space O(bytes) (expected, amortized).
    void putRow(Part part, const std::string& key, std::string text);
    // Erase the row.
    // Time O(bytes + T), space O(S) (expected).
    void eraseRow(Part part, const std::string& key);
    // Copy the complete.
    // Time O(bytes + sections), space O(bytes + sections).
    void copyComplete(const std::string& path);

    /// Called whenever a journal line is taken, with each unmodelled table in
    /// it and its text: how the gateway passes a changed table on.
    std::function<void(const std::string& key, const std::string& text)> onTableWritten;
    /// The same for an account row: its key and whether it still exists.
    std::function<void(const std::string& key)> onAccountWritten;

    // -- accounts ----------------------------------------------------------

    /// Case-insensitive: accounts keep the spelling they registered with, but
    /// nobody remembers their own capitalisation, and letting "Bob" and "bob"
    /// coexist is a free impersonation vector.
    /// Find an account by username.
    /// Time O(keyBytes), space O(1) (expected).
    Account* findUser(const std::string& username);
    // Find an account by username.
    // Time O(keyBytes), space O(1) (expected).
    const Account* findUser(const std::string& username) const;
    // Find an account by user ID.
    // Time O(keyBytes), space O(1) (expected).
    Account* findUserById(const std::string& userId);
    // Find an account by user ID.
    // Time O(keyBytes), space O(1) (expected).
    const Account* findUserById(const std::string& userId) const;

    /// The stored spelling of `username`, or empty if there is no such
    /// account.
    /// Get the canonical username.
    /// Time O(bytes), space O(bytes).
    std::string canonicalUsername(const std::string& username) const;

    /// `createdFromHash` stamps the account with accountAddressHash(...) of the
    /// address that asked for it, so creatorStanding can size that address's
    /// allowance across restarts. Empty means "creator unknown", which counts
    /// for and against nobody -- the in-memory and global limits still apply.
    /// Create a user account.
    /// Time O(T), space O(S) (including createAccount()).
    CreateResult createUser(const std::string& username, const std::string& password,
                            const std::string& createdFromHash = {});

    /// A guest account: named `User` and eight digits (guestUsername), with a
    /// random password nobody is told, `guest` set and `passwordChosen`
    /// cleared. Its only credential is whatever session the caller mints for
    /// it. A real bcrypt hash rather than an empty or sentinel one, so that no
    /// password -- not even an empty one, on a build that predates the flag --
    /// opens it. Hashed at bcrypt's MINIMUM cost: the cost is there to slow a
    /// guess at a password a person chose, and nobody guesses 256 random bits
    /// however fast each try is -- while at the full cost every first visit
    /// would be tens of milliseconds of CPU anyone could ask for.
    /// Create the guest.
    /// Time O(bytes + T), space O(bytes + S).
    CreateResult createGuest(const std::string& createdFromHash = {});

    /// Whether `username` has the shape guest accounts are given: `User` and
    /// eight digits. A name the guests own, which SetUsername will not hand a
    /// player; NOT a test of whether an account is a guest -- Account::guest is.
    /// Check for a guest username.
    /// Time O(items), space O(1).
    static bool isGuestUsername(const std::string& username);

    /// Files the account `userId` under `username` instead, and ends its guest
    /// standing: a guest names itself once. Moves everything this class keys
    /// on the name -- the account row (in place, keeping the file's order),
    /// both indices and every session record, so the tokens the account holds
    /// still resume -- and nothing else: the guild table and the like are the
    /// caller's. Refuses, with a sentence in `reasonOut`, a name validUsername
    /// refuses, a guest-shaped name, or one another account holds in any case.
    /// `keepGuest` leaves a guest's standing as it was: an admin's rename
    /// (`/admin rename`) is not the guest's own once-only choice.
    /// Rename the user.
    /// Time O(keys * bytes + T), space O(bytes + S) (expected).
    bool renameUser(const std::string& userId, const std::string& username, std::string& reasonOut,
                    bool keepGuest = false);

    /// A stable, non-reversible label for an address, for the per-address
    /// registration cap.
    ///
    /// Salted with a secret stored in the database file, so the value cannot be
    /// matched back to an address by hashing a candidate list -- the file and
    /// every backup of it would otherwise be a de-anonymisable log of who
    /// played from where. The salt is generated once and persisted: a fresh one
    /// each boot would silently reset the cap it exists to enforce.
    /// Get the account address hash.
    /// Time O(bytes + log fields + items), space O(bytes).
    std::string accountAddressHash(const std::string& addressKey);

    /// The secret salt stored in the database file (`ipSalt`), generated and
    /// persisted on first use. Never sent to a client: the editor does not list
    /// it. Besides the address hashes above, it keys the database editor's key
    /// (see server/admin_db_key.h).
    /// Get the server secret.
    /// Time O(bytes + log fields + items), space O(bytes) (expected, amortized).
    std::string serverSecret();

    /// What the accounts `addressHash` created have done since: how many made
    /// in the last `idleWindowMillis` have never been played, and how many made
    /// in the last `standingWindowMillis` have. "Played" is anything past the
    /// starter kit (isStarterProgress). Walks only that address's own accounts,
    /// newest first, and stops at the standing window -- an index kept beside
    /// the accounts, so the cost is the address's recent accounts, never the
    /// whole user table.
    struct CreatorStanding {
        int idleToday = 0;
        int played = 0;
    };
    // Get the creator standing.
    // Time O(items * bytes + T), space O(1) (expected).
    CreatorStanding creatorStanding(const std::string& addressHash, std::int64_t idleWindowMillis,
                                    std::int64_t standingWindowMillis) const;

    /// Deletes an account and the progress record behind it, by any spelling
    /// of the name. Returns false when there is no such account.
    ///
    /// Sessions go with it: a token that outlived its account would resolve to
    /// nothing on the next resume, and resolveSession would drop it anyway --
    /// but doing it here means the file never carries the orphans at all.
    /// Erase the user.
    /// Time O(n^2 + T), space O(bytes + keys + S) (including findUser() and erase()).
    bool eraseUser(const std::string& username);

    /// True when this record is a brand-new account that has done nothing: no
    /// XP, no skin, and nothing in the inventory or loadout beyond the starter
    /// kit. The guest sweep keeps anything that fails this, because a guest
    /// who actually played is a player.
    /// Check for a starter progress.
    /// Time O(slots + log fields), space O(1).
    static bool isStarterProgress(const PlayerRecord& record);

    /// Checks a password and, on success, stamps lastActiveAt. An account
    /// still holding a plaintext password from the old import is upgraded to
    /// bcrypt here, on the one occasion the password is available.
    /// Check the supplied password.
    /// Time O(bytes + rounds + passwordBytes), space O(bytes).
    bool verifyPassword(const std::string& username, const std::string& password);

    /// Replaces an account's password with a fresh bcrypt hash at the current
    /// cost. Checks the new password against validPassword first and reports
    /// why through `reasonOut`, so a caller never stores something the rules
    /// would have refused.
    ///
    /// Says nothing about the OLD password: proving the account is yours is
    /// the caller's job, and a database that also demanded it could not be
    /// used by an administrative reset. It does not revoke sessions either --
    /// see revokeSessionsForUser, which the caller decides the timing of.
    /// Sets `passwordChosen`: whoever set it, somebody now knows it.
    ///
    /// Never an ADMIN's password (kAdminPasswordLocked), whoever asks and
    /// whatever either side's tier: see the body for why.
    /// Change the account password.
    /// Time O(bytes + rounds + passwordBytes), space O(bytes).
    bool setPassword(const std::string& username, const std::string& password, std::string& reasonOut);
    /// What every road to an admin's password answers.
    static constexpr const char* kAdminPasswordLocked = "Admin passwords cannot be changed.";

    /// The account rules, and the only copy of them: 3 to 16 of letters,
    /// digits and underscore, starting with a letter; a password of 8 to 72
    /// bytes with no control characters. Registration asks them before it
    /// spends anything (GameServer::handleRegister) and createUser asks again,
    /// so the two cannot drift into a name the first lets through and the
    /// second refuses; setPassword holds a new password to the same rule.
    /// Login asks neither: an account made under an older, looser rule must
    /// still be able to sign in. `reasonOut` is a sentence for the player.
    /// `terms` is the chat filter's lists the name is held to: the server's
    /// own (chatTerms) wherever there is a database to ask.
    /// Validate the username.
    /// Time O(bytes + T), space O(S) (including blockedWordInName()).
    static bool validUsername(const std::string& username, std::string& reasonOut,
                              const ChatTerms& terms = ChatTerms::builtIn());
    // Validate the password.
    // Time O(bytes), space O(1).
    static bool validPassword(const std::string& password, std::string& reasonOut);

    /// bcrypt cost for new and upgraded passwords. Clamped to bcrypt's legal
    /// range. Tests lower it; a production server has no reason to.
    /// Set the password cost.
    /// Time O(1), space O(1).
    void setPasswordCost(int cost);

    // Get the usernames.
    // Time O(1), space O(1).
    const std::vector<std::string>& usernames() const { return users_.keys(); }
    // Count registered users.
    // Time O(1), space O(1).
    std::size_t userCount() const { return users_.size(); }

    // -- sessions ----------------------------------------------------------

    /// Mints a session and returns the RAW token. This is the only moment the
    /// raw token exists server-side; only its hash is kept, so it cannot be
    /// recovered from the database or from a backup.
    /// Create the session.
    /// Time O(bytes + T), space O(bytes + S).
    std::string createSession(const std::string& userId, const std::string& username);

    /// Resolves a raw token. Returns null for unknown, expired, or orphaned
    /// tokens -- and drops the stored record in the latter two cases, so a
    /// deleted account, or one whose name was taken over, can never be
    /// resumed into. A token of an account with no chosen password is pushed
    /// out another kSessionTtlMillis each time it resolves: it is the only key
    /// to that account, and a guest who plays once a month must not lose it.
    /// Resolve the session.
    /// Time O(bytes + T), space O(S).
    const Session* resolveSession(const std::string& token);

    // Revoke the session.
    // Time O(T), space O(S) (including erase() and sha256Hex()).
    void revokeSession(const std::string& token);
    /// Revokes every session of one account (password change, ban, logout
    /// everywhere). Returns how many were dropped.
    /// Revoke the sessions for user.
    /// Time O(strings + keys * bytes + T), space O(keys + S) (including erase()).
    int revokeSessionsForUser(const std::string& username);
    // Remove stale the expired sessions.
    // Time O(keys + strings + T), space O(keys + S) (including erase()).
    int pruneExpiredSessions();

    // -- progress ----------------------------------------------------------

    /// The record for `userId`, created empty if absent. Mutating the result
    /// does not mark the database dirty -- the caller knows whether it changed
    /// anything and must call markDirty(). Taking it at all marks the row
    /// changed for the journal, which rewrites the whole row before the next
    /// send: a path that only READS uses findProgress().
    /// Get the progress.
    /// Time O(1), space O(1).
    PlayerRecord& progress(const std::string& userId);
    /// Puts a playing flower's XP (onto the maze track when `maze`) and stars
    /// on its record: progress() for exactly that change, which keeps the
    /// rest of the row rendered (PlayerRecord::RenderedParts). It is made on
    /// every tick either moves, and the row goes into the journal each time.
    /// Set the live progress.
    /// Time O(log fields + bytes), space O(1).
    void setLiveProgress(const std::string& userId, bool maze, double totalXp, double stars);
    /// Holds where an account's flower was when its player dropped, stamped
    /// with the time.
    /// Set the logout spot.
    /// Time O(1), space O(1).
    void setLogoutSpot(const std::string& userId, const LogoutSpot& spot);
    /// The held spot, cleared as it is handed out. Nothing held (and nothing
    /// written) when there is none; nothing held either, though it is cleared,
    /// once it is older than kLogoutSpotKeepMillis.
    /// Take the logout spot.
    /// Time O(bytes), space O(1).
    LogoutSpot takeLogoutSpot(const std::string& userId);
    /// progress(userId).recordKill(...), keeping the rendered inventory: a
    /// farming flower's row goes into the journal on every kill, and only its
    /// kill counts changed. Returns the row, for a change to its head (stars,
    /// XP) only -- never to its inventory or kill counts.
    /// Record the kill.
    /// Time O(kills + log fields + bytes), space O(bytes) (amortized).
    PlayerRecord& recordKill(const std::string& userId, const std::string& mobType, Rarity rarity);
    /// progress(userId).addItem(...), keeping every rendered tier but the one
    /// the item is in: a pickup changes one count in one tier.
    /// Add the item.
    /// Time O(n + T), space O(bytes + S) (amortized).
    void addItem(const std::string& userId, Rarity rarity, const std::string& itemType, int delta);
    // Find the progress.
    // Time O(keyBytes), space O(1) (expected).
    const PlayerRecord* findProgress(const std::string& userId) const;

    /// Claims today's daily-login reward for `userId`, if it is not claimed
    /// already, and reports the resulting streak. Called once per successful
    /// authentication; calling it twice on the same UTC day is a no-op that
    /// still reports the current state, which is what a reconnect needs.
    /// Process the daily streak.
    /// Time O(bytes), space O(bytes).
    DailyStreakResult processDailyStreak(const std::string& userId);
    /// Every userId with a progress record, in stored order. Read with
    /// findProgress(); reach for progress() only for the rows actually being
    /// changed, so a sweep does not throw away every row's cached text.
    /// Get the player IDs.
    /// Time O(1), space O(1).
    const std::vector<std::string>& playerIds() const { return players_.keys(); }

    // Set the clock.
    // Time O(1), space O(1).
    void setClock(ClockFn fn) { clock_ = fn; }
    /// Unix milliseconds from the active clock.
    /// Read the clock in milliseconds.
    /// Time O(1), space O(1).
    std::int64_t nowMillis() const;

    /// The whole database as JSON, in the shape and key order it is stored in.
    /// Exposed because it is exactly what a backup wants.
    /// Build the JSON representation of the database.
    /// Time O(rows * log rows + bytes + T), space O(bytes + S) (including row conversion).
    Json toJson() const;

    /// What save() writes: byte for byte toJson().dump(0), but assembled from
    /// each row's cached text (see Table) instead of rebuilt as a tree.
    /// Encode the database as JSON.
    /// Time O(rows + bytes + T), space O(bytes + S) (including row formatting).
    std::string serialise() const;

    // -- backups -----------------------------------------------------------
    //
    // Timestamped snapshots kept ONE LEVEL ABOVE the runtime directory, in
    // db_backups/, so a redeploy that replaces dist/ cannot delete them. The
    // `update` command takes one before it touches a single file and aborts if
    // it cannot, which is the only reason a self-installing server is safe to
    // have at all.
    //
    // That directory is shared. The TypeScript server wrote its snapshots
    // there under the same `inventory-<time>-<label>.json` pattern, and an
    // operator may keep copies of their own beside them, so a name in that
    // pattern says nothing about who wrote it. This build's own snapshots end
    // `.snapshot.json` -- a dot no label the TypeScript server could write
    // contains -- and only those are ever pruned. Everything else matching
    // `inventory-*.json` is listed, and left exactly where it is.
    //
    // Under Node the directory is the HOST's (server/main.cpp mounts it from
    // the real filesystem, as it does the database's); anything else there is
    // in memory, and a snapshot in memory is gone at the restart it was taken
    // for. So a backup is checked through Node's own fs before it counts, and
    // refused when it is not on the disk -- in a page, which has no disk to
    // put it on, always.

    struct BackupInfo {
        std::string file;
        std::size_t bytes = 0;
        std::int64_t modifiedMillis = 0;
    };

    /// How many of this server's own snapshots are kept. The reference's
    /// MAX_DB_BACKUPS: enough to reach back past a bad deploy, few enough that
    /// they cannot fill a disk.
    static constexpr std::size_t kMaxDatabaseBackups = 30;

    /// What ends the name of every snapshot this build writes. See above.
    static constexpr const char* kSnapshotSuffix = ".snapshot.json";

    /// Writes one snapshot, labelled for whoever asked for it. False with
    /// `errorOut` set on any failure -- a backup that half-wrote, or that
    /// landed somewhere a restart forgets, is not a backup, so the file is
    /// verified by length, and under Node on the host's own disk, before it
    /// counts.
    /// Write a backup of the database.
    /// Time O(rows + bytes + T), space O(largestChunk + backups + S).
    /// Including pretty printing and pruning.
    bool backup(const std::string& label, BackupInfo& out, std::string& errorOut);

    /// Existing snapshots, newest first: every `inventory-*.json` in the
    /// directory, whoever wrote it.
    /// List the backups.
    /// Time O(files + backups * log backups), space O(backups).
    std::vector<BackupInfo> listBackups() const;

    /// Where those snapshots live, derived from the database's own path.
    /// Get the backup directory.
    /// Time O(bytes), space O(bytes).
    std::string backupDirectory() const { return backupDirectoryFor(path_); }

    /// The same rule for a database path that is not open yet. The ONE copy:
    /// server/main.cpp mounts this directory from the host before start()
    /// opens anything, and a mount and a writer that worked the path out
    /// separately could disagree.
    /// Find the backup directory.
    /// Time O(bytes), space O(bytes).
    static std::string backupDirectoryFor(const std::string& databasePath);

    /// Whether `name`, a bare file name, is one backup() writes:
    /// `inventory-<YYYY-MM-DDTHH-MM-SS-mmmZ>-<label>.snapshot.json`. The only
    /// files pruning may delete.
    /// Match the name against this server's snapshots.
    /// Time O(bytes), space O(bytes).
    static bool isOwnSnapshotName(const std::string& name);

    /// One unmodelled top-level table, read exactly as the file stores it.
    ///
    /// Separate from rawTable() because that one COERCES its value to an
    /// object. That is right for the dictionaries it was written for and fatal
    /// for `notifications`, which is stored as an ARRAY, the shape the browser
    /// build gave it: one coercing read would replace the whole feed with
    /// `{}`. Returns a null Json when the table is absent.
    /// Read the stored table.
    /// Time O(log fields), space O(1).
    const Json& storedTable(const std::string& key) const { return otherTop_[key]; }

    /// Whether the next save writes table `key` from text it already holds
    /// rather than dumping it again: false once rawTable or rawArrayTable has
    /// handed it out since the last save. What keeps a read-only path honest
    /// about which of the three it calls.
    /// Check the table text cached.
    /// Time O(bytes), space O(1) (expected).
    bool tableTextCached(const std::string& key) const { return otherTopText_.count(key) != 0; }

    /// The array-shaped counterpart of rawTable(), for `notifications`.
    ///
    /// rawTable() COERCES its value to an object, which is right for the
    /// dictionaries it was written for and fatal here: one coercing read would
    /// replace the whole feed with `{}`. Creates the table -- and its place in
    /// the key order -- on first access; the caller marks the database dirty.
    /// Get the raw array table.
    /// Time O(bytes + log fields + items), space O(1) (expected, amortized).
    Json& rawArrayTable(const std::string& key);

    /// One of the top-level tables this build does not model, as raw JSON.
    ///
    /// The star codes are genuinely a dictionary of open-ended records that
    /// only one handler ever reads, and a typed mirror of them would be a
    /// lossy copy of the file's own shape. Creates the table -- and its place
    /// in the key order, or a save would drop it again -- on first access; the
    /// caller marks the database dirty.
    /// Get the raw table.
    /// Time O(bytes + log fields + items), space O(1) (expected, amortized).
    Json& rawTable(const std::string& key);

    /// The unmodelled top-level tables that hold an object or an array, in
    /// file order -- what the admin editor lists. `ipSalt` is left out: it is
    /// a secret, not a table, and the address hashes stay unlinkable only for
    /// as long as nobody can read it.
    /// Read the stored table names.
    /// Time O(keys * log fields), space O(keys) (amortized).
    std::vector<std::string> storedTableNames() const;

    // -- the chat filter's terms --------------------------------------------
    //
    // The built-in lists with this server's edits made (server/chat_moderation.h).
    // The edits are the `chatTerms` table, kept with the unmodelled ones so the
    // admin editor can read and fix it -- and whoever writes that table other
    // than setChatTermEdits calls reloadChatTerms after.

    /// The lists every chat line, name and skin name is held to.
    /// Get the chat terms.
    /// Time O(1), space O(1).
    const ChatTerms& chatTerms() const { return chatTerms_; }
    /// What this server changed of the built-in lists, as stored.
    /// Get the chat term edits.
    /// Time O(log fields + T), space O(S) (including fromJson()).
    ChatTermEdits chatTermEdits() const;
    /// Stores `edits` as the table, marks the database dirty, and reads them
    /// into chatTerms.
    /// Set the chat term edits.
    /// Time O(T), space O(S) (including rawTable() and toJson()).
    void setChatTermEdits(const ChatTermEdits& edits);
    /// Reads the table into chatTerms again.
    /// Reload the chat terms.
    /// Time O(T), space O(S) (including applied() and chatTermEdits()).
    void reloadChatTerms();

    // -- address blocks -------------------------------------------------------
    //
    // Address hashes (accountAddressHash, the createdFromHash an account is
    // stamped with) an admin has barred from making accounts, each table
    // hash -> {by, at}, kept with the unmodelled ones so it outlives a restart
    // and the admin editor can read it. Logins are never held to either.
    //
    //   guestBlocks   no guest accounts (`/admin block_guests`); named-account
    //                 Register is not held to it.
    //   signupBlocks  no accounts of any kind (`/admin block_signups`):
    //                 Register and guests both.

    struct AddressBlock {
        std::string hash;
        std::string by;
        std::int64_t atMillis = 0;
    };
    using GuestBlock = AddressBlock;

    // Check whether the guest creation is blocked.
    // Time O(log fields + bytes), space O(bytes).
    bool guestCreationBlocked(const std::string& addressHash) const;
    /// False when it was already blocked (the entry is left as it was).
    /// Block the guest creation.
    /// Time O(log fields + bytes + items), space O(bytes).
    bool blockGuestCreation(const std::string& addressHash, const std::string& by);
    /// False when it was not blocked.
    /// Unblock the guest creation.
    /// Time O(T), space O(S) (including removeAddressBlock()).
    bool unblockGuestCreation(const std::string& addressHash);
    /// Oldest first.
    /// Get the guest blocks.
    /// Time O(n^2), space O(bytes + keys + blocks).
    std::vector<AddressBlock> guestBlocks() const;

    /// Whether `addressHash` may make no account at all. Separate from the
    /// guest block: lifting one leaves the other as it was.
    /// Check whether the signups are blocked.
    /// Time O(log fields + bytes), space O(bytes).
    bool signupsBlocked(const std::string& addressHash) const;
    /// False when it was already blocked (the entry is left as it was).
    /// Block the signups.
    /// Time O(log fields + bytes + items), space O(bytes).
    bool blockSignups(const std::string& addressHash, const std::string& by);
    /// False when it was not blocked.
    /// Unblock the signups.
    /// Time O(T), space O(S) (including removeAddressBlock()).
    bool unblockSignups(const std::string& addressHash);
    /// Oldest first.
    /// Register the blocks.
    /// Time O(n^2), space O(bytes + keys + blocks).
    std::vector<AddressBlock> signupBlocks() const;

  private:
    // The two address-block tables share these; `table` is the table's name.
    // Check whether the address is blocked.
    // Time O(log fields + bytes), space O(bytes).
    bool addressBlocked(const char* table, const std::string& addressHash) const;
    // Add the address block.
    // Time O(log fields + bytes + items), space O(bytes).
    bool addAddressBlock(const char* table, const std::string& addressHash, const std::string& by);
    // Remove the address block.
    // Time O(log fields + fields * bytes + items), space O(bytes).
    bool removeAddressBlock(const char* table, const std::string& addressHash);
    // Get the address blocks.
    // Time O(n^2), space O(bytes + keys + blocks) (amortized).
    std::vector<AddressBlock> addressBlocks(const char* table) const;

    // Clear the in-memory database.
    // Time O(n + T), space O(S).
    void reset();
    bool replica_ = false;
    // Read the top-level database tables.
    // Time O(rows * log rows + T), space O(records + S) (including row decoding).
    bool parseRoot(Json& root, std::string& errorOut);
    /// Applies the journal at journalPath() to `root` (the parsed snapshot),
    /// and leaves the journal open for appending -- truncated after its last
    /// good line, or moved aside and replaced when it is not this snapshot's.
    /// Apply changes recorded in the journal.
    /// Time O(n^2 + T), space O(bytes + S) (amortized).
    void replayJournal(Json& root);
    /// Replaces the journal with an empty one (just the header) for `id`,
    /// staged and renamed so a crash leaves either the old or the new one.
    /// Start the journal.
    /// Time O(bytes), space O(bytes).
    bool startJournal(const std::string& id);
    // Close the journal.
    // Time O(1), space O(1).
    void closeJournal();
    /// Appends `text` whole, or leaves the file as it was.
    /// Append the journal.
    /// Time O(bytes), space O(1).
    bool appendJournal(const std::string& text);
    enum class SnapshotFormat { Compact, Pretty };
    // Collect the sections to include in the snapshot.
    // Time O(sections + keyBytes), space O(sections + keyBytes).
    std::vector<std::string> snapshotSections() const;
    // Returns the byte count, or zero if a write failed. An empty callback
    // warms the row cache and counts bytes without retaining the output.
    // Write a complete database snapshot.
    // Time O(rows + bytes + T), space O(largestChunk + cacheGrowth + S).
    // Including row formatting and writes.
    std::size_t writeSnapshot(const std::string& journalId, SnapshotFormat format,
                              const std::function<bool(const std::string&)>& consume) const;
    /// Records that the unmodelled table `key` changed.
    /// Touch the top.
    /// Time O(bytes + items), space O(1) (amortized).
    void touchTop(const std::string& key);
    /// The background save's slice: assembles until the budget is spent or
    /// the file is complete. False on a write failure.
    /// Build the next part of the database snapshot.
    /// Time O(bytes + rows + T), space O(largestChunk + cacheGrowth + S) (per slice).
    bool assembleSlice(double budgetMillis);
    /// Appends the staged text to the staging file. False on failure.
    /// Write the staged.
    /// Time O(bytes), space O(1).
    bool writeStaged();
    /// The background save's last step: the new file and journal in place.
    /// Finish the background save.
    /// Time O(bytes), space O(bytes).
    SaveProgress finishBackgroundSave();
    // Get the fail background save.
    // Time O(bytes), space O(bytes).
    SaveProgress failBackgroundSave(const std::string& why);

    struct BackgroundSave {
        std::string journalId;
        std::string tmpPath;
        int fd = -1;
        std::string staged; ///< assembled, not yet written
        std::uint64_t written = 0;
        /// The top-level keys in snapshot order, fixed
        /// at the start: a table made since is in the new journal.
        std::vector<std::string> sections;
        std::size_t section = 0;
        bool firstKey = true;
        bool inTable = false;
        char rowSeparator = '{';
        std::size_t row = 0; ///< watched by the table being walked
        bool assembled = false;
        int syncTicket = 0; ///< the staging file's async sync
    };
    std::unique_ptr<BackgroundSave> save_;
    std::string saveError_;
    /// The next journal while a background save runs (see above).
    int journalNextFd_ = -1;
    std::uint64_t journalNextBytes_ = 0;
    /// The journal's own async sync (Node), so a slow disk never waits on one.
    int journalSyncTicket_ = 0;
    // Create a new user ID.
    // Time O(bytes), space O(1) (expected, amortized).
    std::string newUserId();
    // Index the user.
    // Time O(bytes), space O(bytes) (expected).
    void indexUser(const std::string& storedKey, const Account& account);
    // Create the account.
    // Time O(bytes + T), space O(bytes + S).
    CreateResult createAccount(const std::string& username, const std::string& password,
                               const std::string& createdFromHash, int cost);

    Table<Account> users_;
    Table<PlayerRecord> players_;
    Table<Session> sessions_;

    /// lowercase username -> the key it is stored under, and userId -> the
    /// same. Both are derived indices, rebuilt on load and maintained on
    /// insert; neither is serialised.
    std::unordered_map<std::string, std::string> usersByLowerName_;
    std::unordered_map<std::string, std::string> usersById_;
    /// createdFromHash -> the userIds that address made, oldest first. Derived
    /// like the two above: sorted by createdAt once a load is done, appended to
    /// as accounts are made, and what creatorStanding walks.
    std::unordered_map<std::string, std::vector<std::string>> usersByCreator_;

    /// Top-level keys we do not model -- codes, notifications, guilds,
    /// apiKeys, customSkins -- held as raw JSON and written back untouched.
    Json otherTop_ = Json::object();
    /// Each of those tables as last serialised, on Table's terms: whatever
    /// hands one out mutably (rawTable, rawArrayTable, the salt) drops it.
    mutable std::unordered_map<std::string, std::string> otherTopText_;
    /// Original top-level key order, so a save does not move `players` to the
    /// front of a file that had it elsewhere.
    std::vector<std::string> topKeyOrder_;
    /// The last save's size, to reserve the next one's buffer in one go.
    std::size_t lastSaveBytes_ = 0;
    /// The `chatTerms` table, applied to the built-in lists.
    ChatTerms chatTerms_ = ChatTerms::builtIn();

    /// Unmodelled tables changed since the journal last wrote, in order.
    std::vector<std::string> touchedTop_;

    /// What the journal writes for a progress row that only changed in the
    /// ways a farming flower's does on almost every tick -- its XP and stars,
    /// a kill count, the stack it just picked up -- in place of the whole
    /// row. A veteran's row is tens of kilobytes, and writing all of it each
    /// time was most of what the journal cost, and what filled it to
    /// kJournalSaveBytes (and so forced a snapshot) every few seconds.
    ///
    /// Each part is written as the value it has when the line is taken, not
    /// as a delta, so a patch replayed onto a row that already has it changes
    /// nothing. Replayed onto the row as the snapshot or an earlier line left
    /// it, it puts exactly the same text back: anything that would change the
    /// row's SHAPE -- a new tier in the bag, a first kill count -- is written
    /// as the whole row instead (Database::patchRow).
    struct RowPatch {
        /// totalXP, mazeTotalXP and stars.
        bool progress = false;
        /// (mob, tier) pairs whose kill count changed, once each.
        std::vector<std::pair<std::string, std::string>> kills;
        /// Stored-inventory tiers that changed, once each: written whole, as
        /// the row's text has them (the worn petals added back). For a stack
        /// that came or went, which moves the rest of its tier's text.
        std::vector<std::string> tiers;
        /// (tier, item) stacks whose count changed and that the bag held
        /// before and after, once each, in no tier `tiers` names: each is
        /// written alone, as its count stands in the row's text. A pickup
        /// onto a stack the flower already has -- nearly every one -- is a
        /// few dozen bytes this way, where its tier was kilobytes.
        std::vector<std::pair<std::string, std::string>> items;
    };
    /// Pending patches by user id, and the order they were first made in,
    /// which is the order a line writes them in.
    std::unordered_map<std::string, RowPatch> patches_;
    std::vector<std::string> patchOrder_;
    /// The row to change in place, with `patch` set to what to note the
    /// change in -- or null when the change must reach the journal as the
    /// whole row: on a replica, whose rows travel whole, or for a row already
    /// waiting to be written whole. Null with no row at all.
    /// Patch the row.
    /// Time O(log fields + bytes), space O(1) (expected, amortized).
    PlayerRecord* patchRow(const std::string& userId, RowPatch*& patch);
    /// Appends the pending patches to `line` as a `"patch"` section and
    /// forgets them. Rows that are written whole in the same line, or that
    /// no longer exist, are skipped.
    /// Collect the pending database changes.
    /// Time O(changes + bytes + T), space O(bytes + S) (including row conversion).
    void takePatches(std::string& line, bool& any);

    /// The id the snapshot on disk names its journal by; empty for a file no
    /// journalling build has saved yet.
    std::string journalId_;
    int journalFd_ = -1;
    std::uint64_t journalBytes_ = 0;
    bool journalUnsynced_ = false;
    std::int64_t lastJournalSyncMillis_ = 0;
    /// The last append or rotation failed: the journal is not trustworthy
    /// until a snapshot has made it unnecessary.
    bool journalBroken_ = false;
    int journalLinesReplayed_ = 0;
    std::string journalNote_;
    /// Lines built but not yet on disk because an append failed; written
    /// ahead of the next line, or made moot by the next snapshot.
    std::string journalBacklog_;

    std::string path_;
    bool loadFailed_ = false;
    bool dirty_ = false;
    bool everWrote_ = false;
    std::int64_t lastWriteMillis_ = 0;
    int passwordCost_ = crypto::kBcryptDefaultCost;
    ClockFn clock_ = nullptr;
};

// -- one row as JSON ---------------------------------------------------------
//
// The conversions load() and save() use, exposed for the admin database editor
// (server/admin_db.cpp). An edit is applied to a row's JSON and then read back
// through the SAME parse a load does, so what the editor leaves in memory is
// exactly what the next restart would read off disk: a value the parse would
// drop or clamp is dropped or clamped now, where the admin can see it, rather
// than surviving in memory until the first restart quietly loses it.

// Get the player record JSON.
// Time O(T), space O(S) (including playerToJson()).
Json playerRecordJson(const PlayerRecord&);
/// playerRecordJson(record).dump(0), byte for byte, written without the tree.
/// Get the player record text.
/// Time O(T), space O(S) (including playerToText()).
std::string playerRecordText(const PlayerRecord&);
// Parse the player record.
// Time O(T), space O(S) (including playerFromJson()).
PlayerRecord parsePlayerRecord(const Json&);
// Get the account record JSON.
// Time O(n^2), space O(bytes).
Json accountRecordJson(const Account&);
/// `storedKey` is the name the row is filed under, which the parse falls back
/// to when the JSON carries no username of its own.
/// Parse the account record.
/// Time O(fields + items + bytes + T), space O(bytes + S) (including account decoding).
Account parseAccountRecord(const Json&, const std::string& storedKey);

} // namespace flix
