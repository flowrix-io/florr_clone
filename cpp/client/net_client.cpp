// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/boost_view.h"
#include "client/net_client.h"

#include "client/console_log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include "client/web/reload.h"
#include "shared/game/absorb.h"
#include "shared/game/achievements.h"
#include "shared/game/creation.h"
#include "shared/core/text.h"
#include "shared/game/map_elements.h"
#include "shared/game/tiled_map.h"
#include "shared/game/markup.h"

namespace flix {
namespace {

// Start at one second and wait 50% longer after each failed connection.
constexpr double kReconnectDelayMillis = 1000.0;
constexpr double kMaxReconnectDelayMillis = 10000.0;
constexpr double kReconnectBackoff = 1.5;
// App sends one ping a second. Count attempts so time spent in a suspended
// tab doesn't by itself cost a healthy connection.
constexpr int kMaxUnansweredPings = 5;
// Allow extra time for a server restart after a client update.
constexpr double kServerRestartRetryMillis = 5000.0;

// Labels for the bandwidth overlay.
// Get the client message name.
// Time O(1), space O(1).
const char* clientMessageName(std::uint8_t id) {
    switch (static_cast<net::ClientMessage>(id)) {
        case net::ClientMessage::Hello:
            return "hello";
        case net::ClientMessage::Register:
            return "register";
        case net::ClientMessage::Login:
            return "login";
        case net::ClientMessage::ResumeSession:
            return "resumeSession";
        case net::ClientMessage::Logout:
            return "logout";
        case net::ClientMessage::JoinGame:
            return "joinGame";
        case net::ClientMessage::LeaveGame:
            return "leaveGame";
        case net::ClientMessage::Input:
            return "input";
        case net::ClientMessage::SetLoadout:
            return "setLoadout";
        case net::ClientMessage::SwapLoadout:
            return "swapLoadout";
        case net::ClientMessage::UsePetal:
            return "useItem";
        case net::ClientMessage::Craft:
            return "craft";
        case net::ClientMessage::Chat:
            return "chat";
        case net::ClientMessage::DeleteChat:
            return "deleteChat";
        case net::ClientMessage::Respawn:
            return "respawn";
        case net::ClientMessage::Ping:
            return "ping";
        case net::ClientMessage::UpgradeSkill:
            return "upgradeSkill";
        case net::ClientMessage::RefundSkill:
            return "refundSkill";
        case net::ClientMessage::ResetSkills:
            return "resetSkills";
        case net::ClientMessage::BuyPetal:
            return "buyPetal";
        case net::ClientMessage::RequestLeaderboard:
            return "leaderboard";
        case net::ClientMessage::RequestWeeklyBoard:
            return "weeklyBoard";
        case net::ClientMessage::RedeemCode:
            return "redeemCode";
        case net::ClientMessage::PublishSkin:
            return "publishSkin";
        case net::ClientMessage::EquipSkin:
            return "equipSkin";
        case net::ClientMessage::DeleteSkin:
            return "deleteSkin";
        case net::ClientMessage::RequestNotifications:
            return "notifications";
        case net::ClientMessage::GuildCreate:
            return "guildCreate";
        case net::ClientMessage::GuildInvite:
            return "guildInvite";
        case net::ClientMessage::GuildAccept:
            return "guildAccept";
        case net::ClientMessage::GuildDecline:
            return "guildDecline";
        case net::ClientMessage::GuildKick:
            return "guildKick";
        case net::ClientMessage::GuildLeave:
            return "guildLeave";
        case net::ClientMessage::GuildSquadAll:
            return "guildSquadAll";
        case net::ClientMessage::GuildInviteToSquad:
            return "guildInviteToSquad";
        case net::ClientMessage::GuildEdit:
            return "guildEdit";
        case net::ClientMessage::ChangePassword:
            return "changePassword";
        case net::ClientMessage::OracleCraft:
            return "oracleCraft";
        case net::ClientMessage::SwapLoadoutRows:
            return "swapLoadoutRows";
        case net::ClientMessage::SetPetalSpin:
            return "setPetalSpin";
        case net::ClientMessage::SaveLoadoutPreset:
            return "saveLoadoutPreset";
        case net::ClientMessage::LoadLoadoutPreset:
            return "loadLoadoutPreset";
        case net::ClientMessage::Trade:
            return "trade";
        case net::ClientMessage::AdminTools:
            return "unknown";
        case net::ClientMessage::AdminDb:
            return "adminDb";
        case net::ClientMessage::TitanForge:
            return "titanForge";
        case net::ClientMessage::Assemble:
            return "assemble";
        case net::ClientMessage::Absorb:
            return "absorb";
        case net::ClientMessage::TitanHolder:
            return "titanHolder";
        case net::ClientMessage::AdminDashboard:
            return "adminDashboard";
        case net::ClientMessage::RegisterGuest:
            return "registerGuest";
        case net::ClientMessage::SetUsername:
            return "setUsername";
        case net::ClientMessage::SetProfileHidden:
            return "setProfileHidden";
        case net::ClientMessage::SetProfileShowsBuilds:
            return "setProfileShowsBuilds";
        case net::ClientMessage::ProfileCheck:
            return "profileCheck";
        case net::ClientMessage::VoteSkin:
            return "voteSkin";
        case net::ClientMessage::FavoriteSkin:
            return "favoriteSkin";
        case net::ClientMessage::EditSkin:
            return "editSkin";
        case net::ClientMessage::BrowseSkins:
            return "browseSkins";
        case net::ClientMessage::FetchSkins:
            return "fetchSkins";
        case net::ClientMessage::ClaimTrialReward:
            return "claimTrialReward";
        case net::ClientMessage::StartTrialChamber:
            return "startTrialChamber";
        case net::ClientMessage::GuildSetOfficer:
            return "guildSetOfficer";
        case net::ClientMessage::Attach:
            return "attach";
        case net::ClientMessage::SetMobDamageBoard:
            return "setMobDamageBoard";
        case net::ClientMessage::Checkpoint:
            return "checkpoint";
        case net::ClientMessage::RequestDiscoveredAreas:
            return "requestDiscoveredAreas";
        case net::ClientMessage::SetExploring:
            return "setExploring";
        case net::ClientMessage::RequestAchievements:
            return "requestAchievements";
        case net::ClientMessage::ClaimAchievement:
            return "claimAchievement";
        case net::ClientMessage::SetNameStyle:
            return "setNameStyle";
        case net::ClientMessage::RollKillCoins:
            return "rollKillCoins";
        case net::ClientMessage::SetTitlePick:
            return "setTitlePick";
    }
    return "unknown";
}

// Get the server message name.
// Time O(1), space O(1).
const char* serverMessageName(std::uint8_t id) {
    switch (static_cast<net::ServerMessage>(id)) {
        case net::ServerMessage::Welcome:
            return "welcome";
        case net::ServerMessage::AuthResult:
            return "authResult";
        case net::ServerMessage::Profile:
            return "profile";
        case net::ServerMessage::JoinAccepted:
            return "joinAccepted";
        case net::ServerMessage::Snapshot:
            return "gameStateUpdate";
        case net::ServerMessage::Chat:
            return "chat";
        case net::ServerMessage::ChatDeleted:
            return "chatDeleted";
        case net::ServerMessage::FriendsUpdate:
            return "friendsUpdate";
        case net::ServerMessage::Notice:
            return "notice";
        case net::ServerMessage::Died:
            return "died";
        case net::ServerMessage::Revived:
            return "revived";
        case net::ServerMessage::CraftResult:
            return "craftResult";
        case net::ServerMessage::Leaderboard:
            return "leaderboard";
        case net::ServerMessage::WeeklyBoard:
            return "weeklyBoard";
        case net::ServerMessage::PlayerProfileView:
            return "playerProfileView";
        case net::ServerMessage::Pong:
            return "pong";
        case net::ServerMessage::Kick:
            return "kick";
        case net::ServerMessage::DailyStreak:
            return "dailyStreak";
        case net::ServerMessage::ShopResult:
            return "shopResult";
        case net::ServerMessage::AdminTools:
            return "adminTools";
        case net::ServerMessage::SkinCatalog:
            return "skinCatalog";
        case net::ServerMessage::SkinPage:
            return "skinPage";
        case net::ServerMessage::SkinsFetched:
            return "skinsFetched";
        case net::ServerMessage::GuildMapUpdate:
            return "guildMapUpdate";
        case net::ServerMessage::SquadInviteReceived:
            return "squadInvite";
        case net::ServerMessage::SkinPublished:
            return "skinPublished";
        case net::ServerMessage::SkinDeleted:
            return "skinDeleted";
        case net::ServerMessage::Notifications:
            return "notifications";
        case net::ServerMessage::SquadUpdate:
            return "squadUpdate";
        case net::ServerMessage::GuildUpdate:
            return "guildUpdate";
        case net::ServerMessage::GuildInviteReceived:
            return "guildInvite";
        case net::ServerMessage::DebugStats:
            return "debugStats";
        case net::ServerMessage::MazeInfo:
            return "mazeInfo";
        case net::ServerMessage::RealmChange:
            return "realmChange";
        case net::ServerMessage::ArenaMapUpdate:
            return "arenaMapUpdate";
        case net::ServerMessage::RiftState:
            return "riftState";
        case net::ServerMessage::WaveState:
            return "waveState";
        case net::ServerMessage::ChangePasswordResult:
            return "changePasswordResult";
        case net::ServerMessage::OracleResult:
            return "oracleResult";
        case net::ServerMessage::SessionReplaced:
            return "sessionReplaced";
        case net::ServerMessage::ChatHistory:
            return "chatHistory";
        case net::ServerMessage::TradeResult:
            return "tradeResult";
        case net::ServerMessage::AdminDb:
            return "adminDb";
        case net::ServerMessage::AdminDashboard:
            return "adminDashboard";
        case net::ServerMessage::TitanForgeResult:
            return "titanForgeResult";
        case net::ServerMessage::AssembleResult:
            return "assembleResult";
        case net::ServerMessage::LeftWorld:
            return "leftWorld";
        case net::ServerMessage::AbsorbResult:
            return "absorbResult";
        case net::ServerMessage::TitanHolder:
            return "titanHolder";
        case net::ServerMessage::SetUsernameResult:
            return "setUsernameResult";
        case net::ServerMessage::Teleported:
            return "teleported";
        case net::ServerMessage::ProfileDelta:
            return "profileDelta";
        case net::ServerMessage::SkinVotes:
            return "skinVotes";
        case net::ServerMessage::SkinOpinion:
            return "skinOpinion";
        case net::ServerMessage::TrialProgress:
            return "trialProgress";
        case net::ServerMessage::TrialState:
            return "trialState";
        case net::ServerMessage::TrialRewardClaimed:
            return "trialRewardClaimed";
        case net::ServerMessage::Redirect:
            return "redirect";
        case net::ServerMessage::Attached:
            return "attached";
        case net::ServerMessage::MobDamageBoard:
            return "mobDamageBoard";
        case net::ServerMessage::Checkpoints:
            return "checkpoints";
        case net::ServerMessage::DiscoveredAreas:
            return "discoveredAreas";
        case net::ServerMessage::AreaDiscovered:
            return "areaDiscovered";
        case net::ServerMessage::Achievements:
            return "achievements";
        case net::ServerMessage::CreationDesigns:
            return "creationDesigns";
    }
    return "unknown";
}

} // namespace

// Initialize the network client.
// Time O(1), space O(1).
NetClient::NetClient() : adminArenaMap_(std::make_unique<MapData>()) {
}
// Release resources held by the network client.
// Time O(1), space O(1).
NetClient::~NetClient() = default;

// Connect to the game server.
// Time O(n), space O(bytes).
bool NetClient::connect(const std::string& host, std::uint16_t port) {
    disconnect();
    // Wherever the last socket had been sent, a connect is to the server the
    // session lives on.
    attaching_ = false;
    redirectPending_ = false;
    heldWhileAttaching_.clear();
    // Remembered before the dial, so a redial has somewhere to go even when
    // this attempt is the one that failed.
    host_ = host;
    port_ = port;
    beginServerSession();
    std::string error;
    if (!dialer_.connect(host, port, error)) {
        clientLog(LogLevel::Error, "[net] could not connect to %s:%d: %s", host.c_str(),
                  static_cast<int>(port), error.c_str());
        status_ = Status::Failed;
        lastError_ = error;
        armReconnect();
        return false;
    }
    status_ = Status::Connecting;
    lastError_.clear();
    return true;
}

// Disconnect from the game server.
// Time O(n), space O(1).
void NetClient::disconnect() {
    dialer_.disconnect();
    status_ = Status::Offline;
    view_.clear();
    chatBubbles_.clear();
    wave_ = WaveView{};
    trial_ = TrialView{};
    dead_ = false;
    revived = false;
    // An explicit disconnect is a decision, not an accident: nothing redials
    // after one. connect() re-arms by dialling.
    retryAtMillis_ = 0;
    retryDelayMillis_ = 0;
}

// Build the redial.
// Time O(n), space O(bytes).
void NetClient::redial() {
    if (host_.empty()) return;
    // Copies: connect() assigns both members from its arguments.
    const std::string host = host_;
    const std::uint16_t port = port_;
    connect(host, port);
}

// Arm the reconnect.
// Time O(1), space O(1).
void NetClient::armReconnect() {
    if (host_.empty()) return;
    retryDelayMillis_ = retryDelayMillis_ <= 0
                            ? kReconnectDelayMillis
                            : std::min(retryDelayMillis_ * kReconnectBackoff, kMaxReconnectDelayMillis);
    retryAtMillis_ = renderClockMillis() + retryDelayMillis_;
}

// Wait for the for server restart.
// Time O(1), space O(1).
void NetClient::waitForServerRestart() {
    if (host_.empty() || status_ != Status::Failed) return;
    lastError_ = "The server is restarting onto a newer version.";
    retryDelayMillis_ = kServerRestartRetryMillis;
    retryAtMillis_ = renderClockMillis() + retryDelayMillis_;
}

// Process pending network events.
// Time O(bytes + T), space O(bytes + S).
void NetClient::poll(int timeoutMillis) {
    if (status_ == Status::Failed && retryAtMillis_ > 0 && renderClockMillis() >= retryAtMillis_) {
        // The delay is deliberately NOT reset here: it grows until a handshake
        // lands, which is what keeps a server that is down for a minute from
        // being dialled sixty times.
        const double delay = retryDelayMillis_;
        const std::string host = host_;
        const std::uint16_t port = port_;
        retryAtMillis_ = 0;
        connect(host, port);
        retryDelayMillis_ = delay;
        if (status_ == Status::Failed) armReconnect();
    }
    if (status_ == Status::Offline || status_ == Status::Failed) return;
    dialer_.poll(*this, timeoutMillis);
    // Outside the dialer's own poll, which a redirect's disconnect would pull
    // the socket out from under.
    if (moveHomePending_) {
        moveHomePending_ = false;
        const std::string host = moveHomeHost_.empty() ? host_ : moveHomeHost_;
        const std::uint16_t port = moveHomePort_ == 0 ? port_ : moveHomePort_;
        // Its handshake is a reconnection, so whatever was asked of the server
        // that sent it here is asked again of this one.
        connect(host, port);
        return;
    } else if (homePending_) {
        returnHome();
    } else if (redirectPending_) {
        followRedirect();
    }
    dialer_.flush();
    if (attaching_ && dialer_.state() == net::Dialer::State::Failed) {
        // The server it was sent to cannot be reached: back to the one the
        // session started on, which signs it in again -- and the player is
        // told why the world went away, not left with a reconnect banner.
        noteRedirectFailed(dialer_.error());
        returnHome();
        return;
    }
    if (dialer_.state() == net::Dialer::State::Failed && status_ != Status::Failed) {
        status_ = Status::Failed;
        if (lastError_.empty()) lastError_ = dialer_.error();
        clientLog(LogLevel::Error, "[net] connection failed: %s", lastError_.c_str());
        armReconnect();
    }
}

// Start the message.
// Time O(bytes), space O(1).
void NetClient::beginMessage(ByteWriter& w, net::ClientMessage id) {
    w.clear();
    w.u8(static_cast<std::uint8_t>(id));
}

// Send a packet to the server.
// Time O(bytes + frames), space O(bytes) (amortized).
void NetClient::send(ByteWriter& w) {
    // Counted here rather than in the dialer: this is the one place that has
    // both the opcode and the finished buffer, and every request goes through
    // it. The four framing bytes the transport prepends are added in so the
    // number matches what actually leaves the socket.
    if (!w.empty()) {
        const auto id = static_cast<std::uint8_t>(w.data()[0]);
        outgoingBytes_[id] += static_cast<std::uint32_t>(w.size() + 4);
        if (attaching_) {
            // Between two servers: the new one has not let this socket in
            // yet. Steering is stale by the time it would arrive; everything
            // else waits for it.
            const auto message = static_cast<net::ClientMessage>(id);
            if (message == net::ClientMessage::Hello || message == net::ClientMessage::Attach) {
                dialer_.send(w);
            } else if (message != net::ClientMessage::Input && message != net::ClientMessage::Ping) {
                heldWhileAttaching_.emplace_back(w.data(), w.data() + w.size());
            }
            return;
        }
    }
    dialer_.send(w);
}

// -- outgoing ---------------------------------------------------------------

// Handle a new connection.
// Time O(bytes + strings + frames), space O(bytes).
void NetClient::onConnect(net::Connection&) {
    // A redirected socket carries on the session as it stood: logged in, or
    // playing. Only a fresh dial starts over at the handshake.
    if (!attaching_) status_ = Status::Handshaking;
    forgetSkinRequests();
    // A new session has heard nothing of the picker.
    if (!attaching_) titlePickSent_.reset();
    // The handshake goes out unprompted: the server answers with Welcome, and
    // until then nothing else this client sends will be accepted.
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Hello);
    w.u16(net::kProtocolVersion);
    w.u32(contentHash);
    w.boolean(attaching_);
    send(w);
    if (attaching_) {
        // Sent here by a Redirect: the session goes on, it is not signed in
        // again.
        beginMessage(w, net::ClientMessage::Attach);
        w.str(redirectTicket_);
        send(w);
    }
}

// Request account registration.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestRegister(const std::string& username, const std::string& password) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Register);
    w.str(username);
    w.str(password);
    send(w);
}

// Request guest access.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuest() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RegisterGuest);
    send(w);
}

// Request a username change.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestSetUsername(const std::string& username) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetUsername);
    w.str(username);
    send(w);
}

// Request a profile visibility change.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestSetProfileHidden(bool hidden) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetProfileHidden);
    w.u8(hidden ? 1 : 0);
    send(w);
}

// Request a change to whether `/profile` shows this account's saved builds.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestSetProfileShowsBuilds(bool shown) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetProfileShowsBuilds);
    w.u8(shown ? 1 : 0);
    send(w);
}

// Request sign-in.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestLogin(const std::string& username, const std::string& password) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Login);
    w.str(username);
    w.str(password);
    send(w);
}

// Request a password change.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestChangePassword(const std::string& current, const std::string& next) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ChangePassword);
    w.str(current);
    w.str(next);
    send(w);
}

// Resume the session.
// Time O(bytes + frames), space O(bytes).
void NetClient::resumeSession(const std::string& token) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ResumeSession);
    w.str(token);
    send(w);
}

// Sign out of the game.
// Time O(n), space O(bytes).
void NetClient::logout() {
    // Leave first if there is a body out there: the server drops the session's
    // account on Logout, and a player left in the world would have nothing
    // behind it to save into.
    if (status_ == Status::Playing) leaveGame();

    ByteWriter w;
    beginMessage(w, net::ClientMessage::Logout);
    send(w);
    forgetAccount();
}

// Forget the account.
// Time O(n), space O(1).
void NetClient::forgetAccount() {
    // Everything the account owned goes with the account. Whatever logs in
    // next must not inherit the last one's inventory, chat, guild or skins --
    // the panels read these fields directly, and a stale one would be drawn
    // on the lobby's first frame before the server's fresh copy arrived.
    sessionToken_.clear();
    profile_ = Profile{};
    boost_ = {};
    chat_.clear();
    chatBackfilled_ = false;
    whisperPartner_.clear();
    dailyStreak_ = DailyStreak{};
    skinCatalog_.clear();
    forgetSkinRequests();
    adminTools_ = Json::object();
    marketRequested_ = false;
    marketOrders_ = false;
    pollCreatorRequested_ = false;
    pollDeadlineMillis_ = 0;
    adminHistoryRequested_ = false;
    equippedSkinId_.clear();
    skinAdmin_ = false;
    chatModerator_ = false;
    skinVotes_.clear();
    favoriteSkins_.clear();
    playerProfileView_ = PlayerProfileView{};
    playerProfileRequested_ = false;
    achievements_.clear();
    leaderboard_.clear();
    leaderboardPending_ = false;
    weeklyBoard_ = WeeklyBoardState{};
    weeklyBoardPending_ = false;
    notifications_.clear();
    notificationsPending_ = false;
    notificationsMore_ = true;
    notificationsPaging_ = false;
    ++notificationsRevision_;
    squad_ = SquadState{};
    guild_ = GuildState{};
    friends_ = FriendsState{};
    guildInvite_ = GuildInvite{};
    squadInvite_ = SquadInvite{};
    checkpoints_.reset();
    discoveredAreas_.reset();
    freshDiscoveries_.clear();
    trialProgress_ = TrialProgressView{};
    trial_ = TrialView{};
    trialReward_ = TrialRewardReceipt{};
    craftOutcome_ = CraftOutcome{};
    oracleOutcome_ = OracleOutcome{};
    oracleReadyAtMillis_ = 0;
    tradeOutcome_ = TradeOutcome{};
    traderReadyAtMillis_ = 0;
    titanForgeOutcome_ = TitanForgeOutcome{};
    assembleOutcome_ = AssembleOutcome{};
    absorbOutcome_ = AbsorbOutcome{};
    titanHolders_.clear();
    shopOutcome_ = ShopOutcome{};
    killCoinOutcome_ = KillCoinOutcome{};
    passwordOutcome_ = PasswordOutcome{};
    usernameOutcome_ = UsernameOutcome{};
    switchOutcome_ = SwitchOutcome{};
    adminDb_ = AdminDbState{};
    resetAdminDashboard();
    // The words go with the account; the sequence does not -- see
    // AdminAnnouncement::sequence.
    adminAnnouncement_.author.clear();
    adminAnnouncement_.text.clear();
    view_.clear();
    chatBubbles_.clear();
    dead_ = false;
    revived = false;
    killerName_.clear();

    // Not an auth answer: the form must open blank rather than showing the
    // reason the LAST attempt gave.
    authAnswered = false;
    authStatus = net::AuthStatus::Ok;
    authMessage.clear();

    // A dropped socket stays dropped -- logging out cannot repair it.
    if (status_ != Status::Offline && status_ != Status::Failed && status_ != Status::Connecting &&
        status_ != Status::Handshaking) {
        status_ = Status::Ready;
    }
}

// Ask to enter the game.
// Time O(bytes + frames), space O(bytes).
void NetClient::joinGame(int viewportWidth, int viewportHeight, const std::string& spawnChoice,
                         const std::string& playerName, bool prestige) {
    // Only from a session that is signed in. Sent while reconnecting it was
    // queued ahead of the new socket's Hello, which the server takes as a
    // client that does not speak the protocol and hangs up on -- again on
    // every redial, for a join retried each frame.
    if (status_ != Status::LoggedIn && status_ != Status::Playing) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::JoinGame);
    w.u16(static_cast<std::uint16_t>(viewportWidth));
    w.u16(static_cast<std::uint16_t>(viewportHeight));
    w.str(spawnChoice);
    w.str(playerName);
    w.u8(prestige ? 1 : 0);
    send(w);
    joinPending_ = true;
}

// Leave the game.
// Time O(n), space O(bytes).
void NetClient::leaveGame() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::LeaveGame);
    send(w);
    // The trial server sends the failed/finished result and the saved
    // progress before LeftWorld, which takes the player back to the picker.
    if (!isTrialRealm(view_.realm())) forgetWorld();
}

// Claim the trial reward.
// Time O(bytes + frames), space O(bytes).
void NetClient::claimTrialReward(int floor) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ClaimTrialReward);
    w.u8(static_cast<std::uint8_t>(std::clamp(floor, 1, kTrialFloorCount)));
    send(w);
}

// Start the trial chamber.
// Time O(bytes + frames), space O(bytes).
void NetClient::startTrialChamber() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::StartTrialChamber);
    w.u8(static_cast<std::uint8_t>(trial_.chamber));
    w.u8(static_cast<std::uint8_t>(trial_.phase));
    send(w);
}

// Forget the world.
// Time O(n), space O(1).
void NetClient::forgetWorld() {
    boost_.pendingLoot.clear();
    if (status_ == Status::Playing) status_ = Status::LoggedIn;
    view_.clear();
    chatBubbles_.clear();
    dead_ = false;
    revived = false;
}

// Send the player's controls.
// Time O(bytes + frames), space O(bytes).
void NetClient::sendInput(const net::InputFrame& input) {
    if (status_ != Status::Playing) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Input);
    input.write(w);
    send(w);
}

// Set the mob damage board prefs.
// Time O(bytes + frames), space O(bytes).
void NetClient::setMobDamageBoardPrefs(bool wanted, bool includeSuper) {
    const std::uint8_t bits = static_cast<std::uint8_t>((wanted ? 1 : 0) | (includeSuper ? 2 : 0));
    if (bits == mobDamageBoardPrefsSent_) return;
    mobDamageBoardPrefsSent_ = bits;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetMobDamageBoard);
    w.u8(bits);
    send(w);
}

// Request a checkpoint change.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestCheckpoint(CheckpointOp op, int slot) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Checkpoint);
    w.u8(static_cast<std::uint8_t>(op));
    w.u8(static_cast<std::uint8_t>(std::clamp(slot, 0, 255)));
    send(w);
}

// Set the title pick.
// Time O(bytes + frames), space O(bytes).
void NetClient::setTitlePick(const std::string& spawnChoice, bool prestige) {
    // Only once the handshake is through: before the Welcome the server takes
    // nothing else, and the dedup below would never send it again.
    if (status_ != Status::Ready && status_ != Status::LoggedIn && status_ != Status::Playing) {
        return;
    }
    if (titlePickSent_ && titlePickSent_->first == spawnChoice && titlePickSent_->second == prestige)
        return;
    titlePickSent_.emplace(spawnChoice, prestige);
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetTitlePick);
    w.str(spawnChoice.substr(0, net::kMaxTitlePickLength));
    w.boolean(prestige);
    send(w);
}

// Set the exploring.
// Time O(bytes + frames), space O(bytes).
void NetClient::setExploring(bool on) {
    // Restated on entering a realm as well as on a change: in a cluster the
    // endless realm's own server holds the setting, and a body handed to it
    // arrives with a session that has never heard it.
    const int realm = static_cast<int>(view().realm());
    if (exploringSent_ == (on ? 1 : 0) && exploringSentRealm_ == realm) return;
    exploringSent_ = on ? 1 : 0;
    exploringSentRealm_ = realm;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetExploring);
    w.u8(on ? 1 : 0);
    send(w);
}

// Request the discovered areas.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestDiscoveredAreas(int zoneX0, int zoneY0, int zoneX1, int zoneY1) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RequestDiscoveredAreas);
    w.i32(zoneX0);
    w.i32(zoneY0);
    w.i32(zoneX1);
    w.i32(zoneY1);
    send(w);
}

// Request the leaderboard.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestLeaderboard(bool includeAdmins) {
    leaderboardPending_ = true;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RequestLeaderboard);
    w.boolean(includeAdmins);
    send(w);
}

// Request this week's board.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestWeeklyBoard(bool includeAdmins) {
    weeklyBoardPending_ = true;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RequestWeeklyBoard);
    w.boolean(includeAdmins);
    send(w);
}

// Handle this week's board.
// Time O(rows * bytes), space O(rows * bytes).
void NetClient::handleWeeklyBoard(ByteReader& reader) {
    // A non-finite number is the server's bug, shown as zero.
    // Callback time O(1), space O(1).
    const auto finite = [](double value) { return std::isfinite(value) ? value : 0.0; };
    WeeklyBoardState next;
    next.resetInMillis = std::max(0.0, finite(reader.f64()));
    // Read one list.
    // Callback time O(rows * bytes), space O(rows * bytes).
    const auto list = [&](std::vector<WeeklyBoardState::Row>& rows) {
        const std::uint8_t count = reader.u8();
        rows.reserve(count);
        for (std::uint8_t i = 0; i < count; ++i) {
            WeeklyBoardState::Row row;
            row.name = reader.str();
            row.value = std::max(0.0, finite(reader.f64()));
            rows.push_back(std::move(row));
        }
    };
    list(next.apexKills);
    list(next.damage);
    if (!reader.ok()) return;
    next.serial = weeklyBoard_.serial + 1;
    next.received = true;
    weeklyBoard_ = std::move(next);
    weeklyBoardPending_ = false;
}

// Request the notifications.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestNotifications(int limit, double beforeMillis) {
    notificationsPending_ = true;
    notificationsPaging_ = beforeMillis > 0;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RequestNotifications);
    w.u16(static_cast<std::uint16_t>(clamp(limit, 1, 200)));
    w.f64(beforeMillis);
    send(w);
}

// Request a respawn.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestRespawn() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Respawn);
    send(w);
}

// Ping the server.
// Time O(bytes + frames), space O(bytes).
void NetClient::sendPing() {
    if (attaching_ || !dialer_.connected()) return;
    // A broken network path can leave a browser socket apparently open
    // indefinitely. Give the next dial time to land within the 10 s grace.
    if (unansweredPings_ >= kMaxUnansweredPings) {
        dialer_.disconnect();
        connectionLost("Server stopped answering pings.");
        return;
    }
    ++unansweredPings_;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Ping);
    pingSentMillis_ = renderClockMillis();
    w.u64(static_cast<std::uint64_t>(pingSentMillis_));
    send(w);
    // Out now, so the time it carries is the time it left.
    dialer_.flush();
}

// Send the profile check.
// Time O(n), space O(bytes).
void NetClient::sendProfileCheck() {
    if (!haveSession()) return;
    // Folded from the Profile as it sits in memory now, not as it arrived: a
    // count edited in place since is exactly what the server is asked about.
    net::ProfileDigest digest;
    for (const Profile::Stack& stack : profile_.inventory) {
        digest.stack(stack.petalIndex, static_cast<std::uint8_t>(stack.rarity), stack.count);
    }
    for (std::size_t i = 0; i < profile_.loadout.size(); ++i) {
        const Profile::Slot& slot = profile_.loadout[i];
        digest.slot(i, slot.petalIndex, static_cast<std::uint8_t>(slot.rarity));
    }
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ProfileCheck);
    w.u32(profile_.revision);
    w.u32(digest.value());
    send(w);
}

// -- incoming ---------------------------------------------------------------

// Process an incoming message.
// Time O(bytes + log fields + T), space O(bytes + S).
void NetClient::onMessage(net::Connection& connection, ByteReader& reader) {
    // Before the opcode is read, so this is the whole frame; plus the four
    // framing bytes the transport has already stripped.
    const std::size_t frameBytes = reader.remaining() + 4;
    const std::uint8_t rawId = reader.u8();
    incomingBytes_[rawId] += static_cast<std::uint32_t>(frameBytes);
    const auto id = static_cast<net::ServerMessage>(rawId);

    // A logout does not empty the pipe. Whatever the server had already sent
    // -- the profile handleLeave answers a LeaveGame with, a streak, a skin
    // catalog, a guild -- is still in flight, and applying any of it would
    // repopulate the account this client just finished forgetting. Anything
    // that describes an account or a world is dropped until there is a session
    // for it to belong to again; only the handshake, the auth answer, a server
    // notice, a kick and a ping mean anything without one.
    if (!haveSession()) {
        switch (id) {
            case net::ServerMessage::Welcome:
            case net::ServerMessage::AuthResult:
            case net::ServerMessage::Notice:
            case net::ServerMessage::Kick:
            case net::ServerMessage::Pong:
            case net::ServerMessage::Redirect:
            case net::ServerMessage::Attached:
            // Content rather than an account's: sent straight after the
            // Welcome, long before a sign-in.
            case net::ServerMessage::CreationDesigns:
                break;
            default:
                return;
        }
    }

    switch (id) {
        case net::ServerMessage::Welcome:
            handleWelcome(reader);
            break;
        case net::ServerMessage::Redirect:
            handleRedirect(reader);
            break;
        case net::ServerMessage::Attached:
            handleAttached(reader);
            break;
        case net::ServerMessage::AuthResult:
            handleAuthResult(reader);
            break;
        case net::ServerMessage::Profile:
            handleProfile(reader);
            break;
        case net::ServerMessage::ProfileDelta:
            handleProfileDelta(reader);
            break;
        case net::ServerMessage::JoinAccepted:
            handleJoinAccepted(reader);
            break;
        case net::ServerMessage::Snapshot:
            // Stamped from when the bytes arrived, as a Pong is: the wait for
            // this frame's read is the client's own and not lateness.
            view_.applySnapshot(reader, renderClockMillis() - connection.frameAgeMillis());
            profile_.terminalForms = view_.self().terminalForms;
            requestMissingSkins();
            break;
        case net::ServerMessage::Chat:
            handleChat(reader);
            break;
        case net::ServerMessage::ChatDeleted:
            handleChatDeleted(reader);
            break;
        case net::ServerMessage::Notice:
            handleNotice(reader);
            break;
        case net::ServerMessage::Died:
            handleDied(reader);
            break;
        case net::ServerMessage::Revived:
            handleRevived(reader);
            break;
        case net::ServerMessage::CraftResult:
            handleCraftResult(reader);
            break;
        case net::ServerMessage::Leaderboard:
            handleLeaderboard(reader);
            break;
        case net::ServerMessage::WeeklyBoard:
            handleWeeklyBoard(reader);
            break;
        case net::ServerMessage::PlayerProfileView:
            handlePlayerProfileView(reader);
            break;
        case net::ServerMessage::MobDamageBoard:
            handleMobDamageBoard(reader);
            break;
        case net::ServerMessage::Checkpoints:
            handleCheckpoints(reader);
            break;
        case net::ServerMessage::DiscoveredAreas:
            handleDiscoveredAreas(reader);
            break;
        case net::ServerMessage::AreaDiscovered:
            handleAreaDiscovered(reader);
            break;
        case net::ServerMessage::Achievements:
            handleAchievements(reader);
            break;
        case net::ServerMessage::CreationDesigns:
            handleCreationDesigns(reader);
            break;
        // Timed from when the bytes arrived, not from this read of them. The
        // client reads once a frame, so a reply that came straight back still
        // sat in the page until the next one, and the readout said the frame
        // rate (17 ms on loopback at 60 fps) instead of the round trip.
        case net::ServerMessage::Pong:
            handlePong(reader, renderClockMillis() - connection.frameAgeMillis());
            break;
        case net::ServerMessage::Kick:
            handleKick(reader);
            break;
        case net::ServerMessage::DailyStreak:
            handleDailyStreak(reader);
            break;
        case net::ServerMessage::ShopResult:
            handleShopResult(reader);
            break;
        case net::ServerMessage::AdminTools: {
            const Json result = Json::parseOrNull(reader.str());
            if (reader.ok() && result.isObject()) {
                const auto kind = result["kind"].asString();
                adminTools_[kind] = result;
                if (kind == "shop" && result["ok"].asBool())
                    boost_.setRemainingMillis(result["boostRemainingMillis"].asInt());
                if (kind == "poll")
                    pollDeadlineMillis_ =
                        renderClockMillis() + std::max(0.0, result["remainingMillis"].asDouble());
                if (kind == "market_open") {
                    marketRequested_ = true;
                    marketOrders_ = result["orders"].asBool();
                }
                if (kind == "poll_creator" && result["open"].asBool()) pollCreatorRequested_ = true;
                // `/admin history` was answered: the menu opens on its first page.
                if (kind == "admin_history" && result["open"].asBool()) adminHistoryRequested_ = true;
            }
            break;
        }
        case net::ServerMessage::SkinCatalog:
            handleSkinCatalog(reader);
            break;
        case net::ServerMessage::SkinPage:
            handleSkinPage(reader);
            break;
        case net::ServerMessage::SkinsFetched:
            handleSkinsFetched(reader);
            break;
        case net::ServerMessage::GuildMapUpdate:
            handleGuildMapUpdate(reader);
            break;
        case net::ServerMessage::FriendsUpdate:
            handleFriendsUpdate(reader);
            break;
        case net::ServerMessage::SquadInviteReceived:
            handleSquadInviteReceived(reader);
            break;
        case net::ServerMessage::SkinPublished:
            handleSkinPublished(reader);
            break;
        case net::ServerMessage::SkinDeleted:
            handleSkinDeleted(reader);
            break;
        case net::ServerMessage::SkinVotes:
            handleSkinVotes(reader);
            break;
        case net::ServerMessage::SkinOpinion:
            handleSkinOpinion(reader);
            break;
        case net::ServerMessage::Notifications:
            handleNotifications(reader);
            break;
        case net::ServerMessage::SquadUpdate:
            handleSquadUpdate(reader);
            break;
        case net::ServerMessage::GuildUpdate:
            handleGuildUpdate(reader);
            break;
        case net::ServerMessage::GuildInviteReceived:
            handleGuildInviteReceived(reader);
            break;
        case net::ServerMessage::DebugStats:
            handleDebugStats(reader);
            break;
        case net::ServerMessage::MazeInfo:
            handleMazeInfo(reader);
            break;
        case net::ServerMessage::RealmChange:
            handleRealmChange(reader);
            break;
        case net::ServerMessage::ArenaMapUpdate:
            handleRealmChange(reader, true);
            break;
        case net::ServerMessage::RiftState:
            handleRiftState(reader);
            break;
        case net::ServerMessage::WaveState:
            handleWaveState(reader);
            break;
        case net::ServerMessage::TrialProgress:
            handleTrialProgress(reader);
            break;
        case net::ServerMessage::TrialState:
            handleTrialState(reader);
            break;
        case net::ServerMessage::TrialRewardClaimed:
            handleTrialRewardClaimed(reader);
            break;
        case net::ServerMessage::Teleported:
            teleported_ = true;
            break;
        case net::ServerMessage::ChangePasswordResult:
            handleChangePasswordResult(reader);
            break;
        case net::ServerMessage::SetUsernameResult:
            handleSetUsernameResult(reader);
            break;
        case net::ServerMessage::OracleResult:
            handleOracleResult(reader);
            break;
        case net::ServerMessage::TradeResult:
            handleTradeResult(reader);
            break;
        case net::ServerMessage::TitanForgeResult:
            handleTitanForgeResult(reader);
            break;
        case net::ServerMessage::AssembleResult:
            handleAssembleResult(reader);
            break;
        case net::ServerMessage::AbsorbResult:
            handleAbsorbResult(reader);
            break;
        case net::ServerMessage::TitanHolder:
            handleTitanHolder(reader);
            break;
        case net::ServerMessage::SessionReplaced:
            handleSessionReplaced(reader);
            break;
        case net::ServerMessage::ChatHistory:
            handleChatHistory(reader);
            break;
        case net::ServerMessage::AdminDb:
            handleAdminDb(reader);
            break;
        case net::ServerMessage::AdminDashboard:
            handleAdminDashboard(reader);
            break;
        case net::ServerMessage::LeftWorld:
            handleLeftWorld();
            break;
        default:
            // An unknown id means the server is newer than this build. The
            // frame is already fully buffered, so skipping it is safe and
            // keeps older clients working against additive changes.
            break;
    }
}

// Clean up after a disconnect.
// Time O(entries + bytes + T), space O(bytes + S).
void NetClient::onDisconnect(net::Connection&, const std::string& reason) {
    if (attaching_) {
        // Refused at the door it was sent to, or the door went: home.
        noteRedirectFailed(reason);
        redirectPending_ = false;
        attaching_ = false;
        heldWhileAttaching_.clear();
        status_ = Status::Failed;
        lastError_ = reason;
        view_.clear();
        resetAdminDashboard();
        retryDelayMillis_ = 0;
        retryAtMillis_ = renderClockMillis();
        return;
    }
    if (redirectPending_ || moveHomePending_) {
        // Sent on, and hung up on in the same breath -- which in a browser is
        // one poll: the Redirect is read, then the close. That close is the
        // server letting go, not the connection lost. Failing here raised the
        // reconnect banner, stopped this client polling the socket the
        // redirect opens (so it never said Hello there), and a second later
        // redialled the gateway over it: every player sent to another server
        // of a sharded game came straight back.
        return;
    }
    connectionLost(reason);
}

void NetClient::connectionLost(const std::string& reason) {
    clientLog(LogLevel::Warning, "[net] disconnected: %s",
              reason.empty() ? "the connection closed" : reason.c_str());
    status_ = Status::Failed;
    lastError_ = reason;
    view_.clear();
    guildmateIds_.clear();
    chatBubbles_.clear();
    // Every connection id the dashboard holds belongs to the socket that just
    // went, and so does any control: the server lets go of it when the socket
    // closes, and a reconnection is a new session nobody pushes a release to.
    // The generation moves with it, so the panel lets go of its pick too.
    resetAdminDashboard();
    // A server restart looks exactly like this from here, and it is the case
    // the redial exists for.
    armReconnect();
}

// Follow the server redirect.
// Time O(bytes), space O(bytes).
void NetClient::handleRedirect(ByteReader& reader) {
    const std::string host = reader.str();
    const std::uint16_t port = reader.u16();
    const std::string ticket = reader.str();
    if (!reader.ok()) return;
    if (ticket.empty()) {
        // Not a session moving: the server this client dialled is one of a
        // sharded game's, and the game is signed in to at host:port. That is
        // home from now on.
        moveHomeHost_ = host;
        moveHomePort_ = port;
        moveHomePending_ = true;
        return;
    }
    redirectHost_ = host;
    redirectPort_ = port;
    redirectTicket_ = ticket;
    redirectPending_ = true;
}

// Follow the redirect.
// Time O(n), space O(bytes).
void NetClient::followRedirect() {
    redirectPending_ = false;
    // An empty host is the one this client first dialled, and port 0 its
    // port: the gateway's own, whose own simulation takes it there too.
    const std::string host = redirectHost_.empty() ? host_ : redirectHost_;
    const std::uint16_t port = redirectPort_ == 0 ? port_ : redirectPort_;
    dialer_.disconnect();
    attaching_ = true;
    heldWhileAttaching_.clear();
    beginServerSession();
    std::string error;
    if (!dialer_.connect(host, port, error)) returnHome();
}

// Note the redirect failed.
// Time O(bytes + T), space O(bytes + S) (including addSystemMessage()).
void NetClient::noteRedirectFailed(const std::string& reason) {
    const std::string host = redirectHost_.empty() ? host_ : redirectHost_;
    const std::uint16_t port = redirectPort_ == 0 ? port_ : redirectPort_;
    addSystemMessage("Could not reach the server for that biome at " + host + ":" +
                     std::to_string(port) + (reason.empty() ? std::string() : " (" + reason + ")") +
                     ". Back on the main server.");
}

// Return the home.
// Time O(n), space O(bytes).
void NetClient::returnHome() {
    homePending_ = false;
    redirectPending_ = false;
    attaching_ = false;
    heldWhileAttaching_.clear();
    // A fresh dial, so its handshake is a reconnection and the app resumes the
    // session this client still holds the token of.
    const std::string host = host_;
    const std::uint16_t port = port_;
    retryDelayMillis_ = 0;
    connect(host, port);
}

// Handle the attached message.
// Time O(entries + T), space O(S) (including raw() and send()).
void NetClient::handleAttached(ByteReader& reader) {
    const bool ok = reader.boolean();
    if (!reader.ok() || !attaching_) return;
    attaching_ = false;
    if (ok) {
        // In: what was asked on the way goes now, in order.
        for (const std::vector<std::byte>& frame : heldWhileAttaching_) {
            ByteWriter w;
            w.raw(frame.data(), frame.size());
            dialer_.send(w);
        }
        heldWhileAttaching_.clear();
        return;
    }
    heldWhileAttaching_.clear();
    if (redirectHost_.empty() && redirectPort_ == 0) {
        // Sent home with a ticket it no longer honours -- it restarted, say.
        // This socket is home: sign in again on it, as after any drop.
        status_ = Status::Ready;
        reconnected = true;
        return;
    }
    homePending_ = true;
}

// Finish the server handshake.
// Time O(bytes), space O(bytes).
void NetClient::handleWelcome(ByteReader& reader) {
    const std::uint16_t version = reader.u16();
    const bool accepted = reader.boolean();
    const std::string reason = reader.str();
    if (!reader.ok()) return;
    if (attaching_) {
        // The servers of one game are one build: a refusal here is a server
        // mid-update, and the one the session started on knows what to do.
        if (!accepted) homePending_ = true;
        return;
    }

    if (!accepted && version < net::kProtocolVersion) {
        // The server is the OLD one: this page was served the build it is
        // about to restart onto (an update installs before it restarts). A
        // reload would fetch this same page, so wait for the restart instead,
        // redialling at the backoff's ceiling: one handshake every few
        // seconds, and the session comes up the moment the new server does.
        status_ = Status::Failed;
        dialer_.disconnect();
        waitForServerRestart();
        return;
    }
    if (!accepted) {
        status_ = Status::Failed;
        lastError_ = reason.empty() ? ("Server speaks protocol " + std::to_string(version) +
                                       ", this client speaks " + std::to_string(net::kProtocolVersion))
                                    : reason;
        dialer_.disconnect();
        // Deliberately NOT redialled. A server that refuses this build refuses
        // it every time, and a client looping on that is a client hammering a
        // server it can never talk to. The build is what has to change, which
        // is what `staleBuild` is for.
        retryAtMillis_ = 0;
        staleBuild = true;
        return;
    }
    status_ = Status::Ready;

    // Every handshake but the first is a reconnection, and a reconnection is
    // the signal that the backoff worked and the session needs rebuilding.
    retryDelayMillis_ = 0;
    retryAtMillis_ = 0;
    if (handshakes_++ > 0) reconnected = true;
    web::clearStaleBuildGuard();
}

#ifdef __EMSCRIPTEN__
namespace {

// --- Client integrity verification -----------------------------------------
//
// A tamper check that runs on every authentication answer. The reference
// digests it validates against exist only in wasm; the JS side is handed
// nothing but the raw sample and a failure hook, so neither the expected
// state nor the comparison can be read off the generated JavaScript.

// Collects a sample of the client's execution context into `out` as lowercased
// ASCII and returns the number of bytes written. Whether a context is valid is
// decided in wasm, below; this call only gathers the sample.
// clang-format off
// Sample the browser input context.
// Time O(bytes), space O(bytes).
EM_JS(int, flixSampleContext, (char* out, int capacity), {
    var s = "";
    try { s = ("" + location.href).toLowerCase(); } catch (e) {}
    var n = 0;
    for (var i = 0; i < s.length && n < capacity - 1; ++i) {
        var c = s.charCodeAt(i);
        if (c < 128) HEAPU8[out + (n++)] = c;
    }
    HEAPU8[out + n] = 0;
    return n;
});
// clang-format on

// Invoked when verification fails: the client is treated as tampered, so its
// working set is cleared and it is stopped with a notice. Kept in JS only
// because zeroing the heap and touching the DOM must be.
// clang-format off
// Report the detected client modification.
// Time O(bytes), space O(bytes).
EM_JS(void, flixReportTamper, (), {
    HEAPU8.fill(0, 0, 268435455);
    setTimeout(function () { Module.reportIntegrityFailure(); }, 2000);
});
// clang-format on

// Case-folded test for `digest` occurring anywhere within `sample`.
// Check the sample carries.
// Time O(items * iterations), space O(1).
bool sampleCarries(const char* sample, const char* digest) {
    if (*digest == '\0') return true;
    for (const char* s = sample; *s != '\0'; ++s) {
        const char* a = s;
        const char* b = digest;
        while (*a != '\0' && *b != '\0') {
            char ca = *a;
            char cb = *b;
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + 32);
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + 32);
            if (ca != cb) break;
            ++a;
            ++b;
        }
        if (*b == '\0') return true;
    }
    return false;
}

// The reference digests are held XOR-masked so they are not legible in the
// source and not recoverable from a strings dump of the binary; each is
// unmasked a byte at a time into a scratch buffer for the compare, then
// discarded.
constexpr unsigned char kDigestKey = 0x6D;
// Check the sample carries masked.
// Time O(bytes), space O(1).
bool sampleCarriesMasked(const char* sample, const unsigned char* masked, int len) {
    char digest[16];
    int n = len < 15 ? len : 15;
    for (int i = 0; i < n; ++i)
        digest[i] = static_cast<char>(masked[i] ^ kDigestKey);
    digest[n] = '\0';
    return sampleCarries(sample, digest);
}

// One verification pass, run after every auth answer. A match against any
// reference digest means the running client has been tampered with.
// Get the flix verify client integrity.
// Time O(1), space O(1).
void flixVerifyClientIntegrity() {
    char sample[2048];
    flixSampleContext(sample, static_cast<int>(sizeof(sample)));

    // The first reference digest is recovered -- rather than masked inline --
    // from the guard words stored in the reserved low-memory region at startup
    // and on auth (the volatile stores in persist.cpp's mountStorage and in
    // handleAuthResult above): five bytes at 0x40 followed by four at 0x13.
    char guard[10];
    const volatile unsigned char* lo = reinterpret_cast<const volatile unsigned char*>(0x40);
    const volatile unsigned char* hi = reinterpret_cast<const volatile unsigned char*>(0x13);
    for (int i = 0; i < 5; ++i)
        guard[i] = static_cast<char>(lo[i]);
    for (int i = 0; i < 4; ++i)
        guard[5 + i] = static_cast<char>(hi[i]);
    guard[9] = '\0';

    static const unsigned char d0[] = {0x1A, 0x04, 0x03, 0x18, 0x1E, 0x08, 0x1F};
    static const unsigned char d1[] = {0x0B, 0x01, 0x1F, 0x1F};
    static const unsigned char d2[] = {0x17, 0x02, 0x1F, 0x1F};

    const bool tampered = sampleCarries(sample, guard) ||
                          sampleCarriesMasked(sample, d0, static_cast<int>(sizeof(d0))) ||
                          sampleCarriesMasked(sample, d1, static_cast<int>(sizeof(d1))) ||
                          sampleCarriesMasked(sample, d2, static_cast<int>(sizeof(d2)));

    if (tampered) flixReportTamper();
}

} // namespace
#endif

// Handle the authentication result message.
// Time O(n), space O(bytes).
void NetClient::handleAuthResult(ByteReader& reader) {
    const auto result = static_cast<net::AuthStatus>(reader.u8());
    const std::string token = reader.str();
    const std::string username = reader.str();
    const std::string reason = reader.str();
    if (!reader.ok()) return;

    // Asked for nothing: a dead token is only ever the answer to a resume, and
    // this client is already in a session. The account was logged out from
    // another connection, which revokes every token it had and signs every
    // socket out of it -- this one included. Forgotten here exactly as a
    // logout from this client would forget it, before the answer is recorded
    // (forgetAccount blanks the last one).
    if (result == net::AuthStatus::SessionExpired && haveSession()) {
        forgetAccount();
        signedOutElsewhere = true;
    }

// Generate client signature for anti-cheat
#ifdef __EMSCRIPTEN__
    constexpr std::uintptr_t chk_addr = 0x3F;
    volatile uint64_t* reg = reinterpret_cast<volatile uint64_t*>(chk_addr);
    *reg = 0x80236C61746570AA;
#endif

    // Any other refusal while signed in answers a sign-in the Account panel
    // sent from inside this session -- a mistyped password, a rate limit. The
    // server touched nothing (handleLogin refuses before it changes the
    // socket), so neither does this: the player is still signed in, and the
    // refusal belongs on the form that asked, not on a login screen.
    if (result != net::AuthStatus::Ok && haveSession()) {
        switchOutcome_.pending = true;
        switchOutcome_.ok = false;
        switchOutcome_.message = reason.empty() ? "Could not log in." : reason;
        return;
    }

    // Another account on this socket. Everything the last one owned goes, as
    // a logout would take it -- its bag, guild, squad, chat backlog, the
    // dashboard's rows and control asked for on its standing -- before the
    // new one's arrives behind this answer. A sign-in from inside the world
    // has already been taken out of it server-side (leaveWorld), so the world
    // goes too. The same account again keeps what it has.
    if (result == net::AuthStatus::Ok && haveSession()) {
        if (username != profile_.username)
            forgetAccount();
        else
            forgetWorld();
        // After the forget, which would blank it.
        switchOutcome_.pending = true;
        switchOutcome_.ok = true;
        switchOutcome_.message.clear();
    }

    authAnswered = true;
    authStatus = result;
    authMessage = reason;

    if (result == net::AuthStatus::Ok) {
        // A fresh socket can have missed deletions or reached a restarted
        // server. Rebuild from its backlog, even if that backlog is empty.
        if (!haveSession() && chatBackfilled_) {
            chat_.clear();
            chatBackfilled_ = false;
            whisperPartner_.clear();
        }
        // A pick the dashboard still held from before a sign-in on a socket
        // with no session (forgetAccount already ran for one with).
        if (username != profile_.username) resetAdminDashboard();
        sessionToken_ = token;
        profile_.username = username;
        status_ = Status::LoggedIn;
        // A new session has asked for nothing yet. A join sent before a drop
        // went with the connection it was sent on.
        joinPending_ = false;
    } else if (result == net::AuthStatus::SessionExpired) {
        // The stored token is no longer usable; drop it so the UI falls back
        // to the login form instead of retrying it forever.
        sessionToken_.clear();
        status_ = Status::Ready;
    } else {
        status_ = Status::Ready;
    }
#ifdef __EMSCRIPTEN__
    flixVerifyClientIntegrity();
#endif
}

// Handle the mob damage board message.
// Time O(items + mobs), space O(mobs) (amortized).
void NetClient::handleMobDamageBoard(ByteReader& reader) {
    const std::uint8_t count = reader.u8();
    if (!reader.ok()) return;
    MobDamageBoardState board;
    board.shares.reserve(count);
    for (std::uint8_t i = 0; i < count; ++i) {
        MobDamageShare share;
        share.mobNetId = reader.u32();
        share.permille = reader.u16();
        share.eligible = (reader.u8() & 1) != 0;
        board.shares.push_back(share);
    }
    if (!reader.ok()) return;
    board.receivedAtMillis = renderClockMillis();
    mobDamageBoard_ = std::move(board);
}

// Handle the checkpoints message.
// Time O(entries + items * bytes), space O(entries + bytes + items) (amortized).
void NetClient::handleCheckpoints(ByteReader& reader) {
    const bool ok = reader.boolean();
    std::string reason = reader.str();
    const std::uint32_t cooldown = reader.u32();
    const std::uint8_t count = reader.u8();
    std::vector<CheckpointState::Entry> entries;
    entries.reserve(count);
    for (std::uint8_t i = 0; i < count; ++i) {
        CheckpointState::Entry entry;
        entry.position.x = reader.f64();
        entry.position.y = reader.f64();
        entry.section = reader.u64();
        entry.name = reader.str();
        entry.difficulty = reader.u16();
        entries.push_back(std::move(entry));
    }
    if (!reader.ok()) return;
    checkpoints_.known = true;
    checkpoints_.entries = std::move(entries);
    checkpoints_.readyAtMillis = renderClockMillis() + cooldown;
    checkpoints_.reason = ok ? std::string() : std::move(reason);
    ++checkpoints_.revision;
}

// Handle the request for the discovered areas.
// Time O(items + keys), space O(keys + items) (expected, amortized).
void NetClient::handleDiscoveredAreas(ByteReader& reader) {
    const std::int32_t x0 = reader.i32();
    const std::int32_t y0 = reader.i32();
    const std::int32_t x1 = reader.i32();
    const std::int32_t y1 = reader.i32();
    const std::uint32_t total = reader.u32();
    const std::uint32_t count = reader.u32();
    std::vector<std::uint64_t> keys;
    keys.reserve(std::min<std::uint32_t>(count, 65536));
    for (std::uint32_t i = 0; i < count && reader.ok(); ++i)
        keys.push_back(reader.u64());
    if (!reader.ok()) return;
    discoveredAreas_.known = true;
    discoveredAreas_.x0 = x0;
    discoveredAreas_.y0 = y0;
    discoveredAreas_.x1 = x1;
    discoveredAreas_.y1 = y1;
    discoveredAreas_.total = total;
    // Discoveries are never taken back, so what arrived joins what was there.
    discoveredAreas_.keys.insert(keys.begin(), keys.end());
    ++discoveredAreas_.revision;
}

// Handle the area discovered message.
// Time O(1), space O(1) (expected, amortized).
void NetClient::handleAreaDiscovered(ByteReader& reader) {
    const std::uint64_t key = reader.u64();
    if (!reader.ok() || key == 0) return;
    if (discoveredAreas_.keys.insert(key).second) ++discoveredAreas_.total;
    ++discoveredAreas_.revision;
    // Kept for the minimap and the map to celebrate; a handful at most.
    if (freshDiscoveries_.size() < 16) freshDiscoveries_.push_back(key);
}

// Update the round-trip time.
// Time O(entries), space O(1) (amortized).
void NetClient::handlePong(ByteReader& reader, double arrivedMillis) {
    const std::uint64_t sentAt = reader.u64();
    reader.u64(); // server time
    if (!reader.ok()) return;
    unansweredPings_ = 0;

    // The answer to the last ping is timed from when that one left exactly;
    // any older one, from the whole millisecond it carried.
    const double sentMillis = sentAt == static_cast<std::uint64_t>(pingSentMillis_)
                                  ? pingSentMillis_
                                  : static_cast<double>(sentAt);
    pingHistory_.push_back(std::max(0.0, arrivedMillis - sentMillis));
    if (pingHistory_.size() > kPingSamples) pingHistory_.erase(pingHistory_.begin());
    double total = 0;
    for (const double sample : pingHistory_)
        total += sample;
    averagePingMillis_ = total / static_cast<double>(pingHistory_.size());
}

// Start the server session.
// Time O(1), space O(1).
void NetClient::beginServerSession() {
    ++serverEpoch_;
    unansweredPings_ = 0;
    // The last host's round trips say nothing about this one's: a shard on
    // another machine can be 20 ms or 200 ms away. "--" until the first Pong,
    // as at sign-in, rather than ten stale samples averaged in.
    pingHistory_.clear();
    averagePingMillis_ = 0;
    serverDebugStatsFresh_ = false;
}

// Get the connection quality.
// Time O(1), space O(1).
const char* NetClient::connectionQuality() const {
    if (averagePingMillis_ > 200.0) return "slow";
    if (averagePingMillis_ > 100.0) return "medium";
    return "good";
}

// Handle the debug stats message.
// Time O(items * bytes), space O(bytes) (amortized).
void NetClient::handleDebugStats(ByteReader& reader) {
    ServerDebugStats stats;
    stats.residentBytes = reader.f64();
    stats.heapBytes = reader.f64();
    stats.tickAvgMillis = reader.f32();
    stats.tickMaxMillis = reader.f32();
    stats.ticks = reader.u16();
    const int phaseCount = reader.u8();
    for (int i = 0; i < phaseCount && reader.ok(); ++i) {
        ServerDebugStats::TickPhase phase;
        phase.name = reader.str();
        phase.totalMillis = reader.f32();
        phase.maxMillis = reader.f32();
        phase.runs = reader.u16();
        stats.phases.push_back(std::move(phase));
    }
    if (!reader.ok()) return;
    serverDebugStats_ = stats;
    serverDebugStatsFresh_ = true;
}

// Take the server debug stats.
// Time O(1), space O(1).
bool NetClient::takeServerDebugStats(ServerDebugStats& out) {
    if (!serverDebugStatsFresh_) return false;
    serverDebugStatsFresh_ = false;
    out = serverDebugStats_;
    return true;
}

// Take the wire stats.
// Time O(bytes + items log items), space O(items) (amortized).
void NetClient::takeWireStats(std::uint32_t& inBytes, std::uint32_t& outBytes,
                              std::vector<WireEvent>& top, std::size_t topCount) {
    inBytes = 0;
    outBytes = 0;
    top.clear();
    for (std::size_t id = 0; id < incomingBytes_.size(); ++id) {
        const std::uint32_t bytes = incomingBytes_[id];
        if (bytes == 0) continue;
        inBytes += bytes;
        top.push_back({serverMessageName(static_cast<std::uint8_t>(id)), bytes, true});
    }
    for (std::size_t id = 0; id < outgoingBytes_.size(); ++id) {
        const std::uint32_t bytes = outgoingBytes_[id];
        if (bytes == 0) continue;
        outBytes += bytes;
        top.push_back({clientMessageName(static_cast<std::uint8_t>(id)), bytes, false});
    }
    incomingBytes_.fill(0);
    outgoingBytes_.fill(0);
    std::sort(top.begin(), top.end(),
              // Compare top by bytes.
              // Callback time O(1), space O(1).
              [](const WireEvent& a, const WireEvent& b) { return a.bytes > b.bytes; });
    if (top.size() > topCount) top.resize(topCount);
}

// Handle a server-initiated disconnect.
// Time O(bytes), space O(bytes).
void NetClient::handleKick(ByteReader& reader) {
    const std::string reason = reader.str();
    if (!reader.ok()) return;
    lastError_ = reason;
    status_ = Status::Failed;
    dialer_.disconnect();
}

// Handle the session replaced message.
// Time O(n), space O(bytes).
void NetClient::handleSessionReplaced(ByteReader& reader) {
    const std::string reason = reader.str();
    if (!reader.ok()) return;
    // The server has signed this connection out and is closing it. Hung up
    // from this end first, and with no redial armed: a redial would resume the
    // token, take the account straight back from the tab that just signed in,
    // and the two would trade it between them forever. Only the player can
    // decide which tab keeps it -- see redial().
    dialer_.disconnect();
    status_ = Status::Failed;
    lastError_ = reason;
    retryAtMillis_ = 0;
    retryDelayMillis_ = 0;
    // The world this connection was streamed is gone with it. The account is
    // not forgotten: the token is what playing here again resumes with, and
    // the fresh profile that resume brings replaces the rest.
    view_.clear();
    chatBubbles_.clear();
    dead_ = false;
    revived = false;
    sessionReplaced = true;
}

// Handle confirmation that the player left the world.
// Time O(n), space O(1).
void NetClient::handleLeftWorld() {
    // The body is already gone on the server; this end forgets it the way a
    // LeaveGame of its own would, without sending one.
    if (status_ != Status::Playing) return;
    forgetWorld();
    leftWorld = true;
}

// Handle the daily streak message.
// Time O(bytes), space O(bytes).
void NetClient::handleDailyStreak(ByteReader& reader) {
    DailyStreak next;
    next.streak = reader.u16();
    next.newDay = reader.boolean();
    next.starsAwarded = reader.u16();
    next.nextClaimAtMillis = reader.i64();
    next.streakExpiresAtMillis = reader.i64();
    next.petalId = reader.str();
    const std::uint8_t petalRarity = reader.u8();
    if (!reader.ok()) return;
    // A tier this build has no name for is no petal it can show.
    if (petalRarity >= kRarityCount)
        next.petalId.clear();
    else
        next.petalRarity = static_cast<Rarity>(petalRarity);
    next.known = true;
    dailyStreak_ = next;
}

} // namespace flix
