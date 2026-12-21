#include "client/boost_view.h"
#include "client/afk_view.h"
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
// net client also contains some anti cheat mechanisms
namespace {

/// The redial backoff, which is the browser socket's own (src/ws_client.ts):
/// a second to start, half again per failure, capped at ten seconds.
constexpr double kReconnectDelayMillis = 1000.0;
constexpr double kMaxReconnectDelayMillis = 10000.0;
constexpr double kReconnectBackoff = 1.5;
/// How often a page newer than the server it reached tries again: the server
/// is between installing an update and restarting onto it.
constexpr double kServerRestartRetryMillis = 5000.0;

/// What the bandwidth readout calls each opcode. The browser keys its
/// per-event byte counters by the socket event name; these are the same names
/// this protocol's messages go by, so the two overlays read alike.
const char* clientMessageName(std::uint8_t id) {
    switch (static_cast<net::ClientMessage>(id)) {
        case net::ClientMessage::Hello:               return "hello";
        case net::ClientMessage::Register:            return "register";
        case net::ClientMessage::Login:               return "login";
        case net::ClientMessage::ResumeSession:       return "resumeSession";
        case net::ClientMessage::Logout:              return "logout";
        case net::ClientMessage::JoinGame:            return "joinGame";
        case net::ClientMessage::LeaveGame:           return "leaveGame";
        case net::ClientMessage::Input:               return "input";
        case net::ClientMessage::SetLoadout:          return "setLoadout";
        case net::ClientMessage::SwapLoadout:         return "swapLoadout";
        case net::ClientMessage::UsePetal:            return "useItem";
        case net::ClientMessage::Craft:               return "craft";
        case net::ClientMessage::Chat:                return "chat";
        case net::ClientMessage::DeleteChat:          return "deleteChat";
        case net::ClientMessage::Respawn:             return "respawn";
        case net::ClientMessage::Ping:                return "ping";
        case net::ClientMessage::UpgradeSkill:        return "upgradeSkill";
        case net::ClientMessage::ResetSkills:         return "resetSkills";
        case net::ClientMessage::BuyPetal:            return "buyPetal";
        case net::ClientMessage::RequestLeaderboard:  return "leaderboard";
        case net::ClientMessage::RedeemCode:          return "redeemCode";
        case net::ClientMessage::PublishSkin:         return "publishSkin";
        case net::ClientMessage::EquipSkin:           return "equipSkin";
        case net::ClientMessage::DeleteSkin:          return "deleteSkin";
        case net::ClientMessage::RequestNotifications:return "notifications";
        case net::ClientMessage::GuildCreate:         return "guildCreate";
        case net::ClientMessage::GuildInvite:         return "guildInvite";
        case net::ClientMessage::GuildAccept:         return "guildAccept";
        case net::ClientMessage::GuildDecline:        return "guildDecline";
        case net::ClientMessage::GuildKick:           return "guildKick";
        case net::ClientMessage::GuildLeave:          return "guildLeave";
        case net::ClientMessage::GuildSquadAll:       return "guildSquadAll";
        case net::ClientMessage::GuildInviteToSquad:  return "guildInviteToSquad";
        case net::ClientMessage::GuildEdit:           return "guildEdit";
        case net::ClientMessage::ChangePassword:      return "changePassword";
        case net::ClientMessage::OracleCraft:         return "oracleCraft";
        case net::ClientMessage::SwapLoadoutRows:     return "swapLoadoutRows";
        case net::ClientMessage::SaveLoadoutPreset:   return "saveLoadoutPreset";
        case net::ClientMessage::LoadLoadoutPreset:   return "loadLoadoutPreset";
        case net::ClientMessage::Trade:               return "trade";
        case net::ClientMessage::AdminDb:             return "adminDb";
        case net::ClientMessage::TitanForge:          return "titanForge";
        case net::ClientMessage::Assemble:            return "assemble";
        case net::ClientMessage::Absorb:              return "absorb";
        case net::ClientMessage::TitanHolder:         return "titanHolder";
        case net::ClientMessage::AdminDashboard:      return "adminDashboard";
        case net::ClientMessage::RegisterGuest:       return "registerGuest";
        case net::ClientMessage::SetUsername:         return "setUsername";
        case net::ClientMessage::SetProfileHidden:    return "setProfileHidden";
        case net::ClientMessage::ProfileCheck:        return "profileCheck";
        case net::ClientMessage::VoteSkin:            return "voteSkin";
        case net::ClientMessage::FavoriteSkin:        return "favoriteSkin";
        case net::ClientMessage::EditSkin:            return "editSkin";
        case net::ClientMessage::BrowseSkins:         return "browseSkins";
        case net::ClientMessage::FetchSkins:          return "fetchSkins";
        case net::ClientMessage::ClaimTrialReward:    return "claimTrialReward";
        case net::ClientMessage::StartTrialChamber:   return "startTrialChamber";
        case net::ClientMessage::GuildSetOfficer:     return "guildSetOfficer";
        case net::ClientMessage::Attach:              return "attach";
        case net::ClientMessage::SetMobDamageBoard:   return "setMobDamageBoard";
        case net::ClientMessage::Checkpoint:          return "checkpoint";
        case net::ClientMessage::RequestDiscoveredAreas: return "requestDiscoveredAreas";
        case net::ClientMessage::SetExploring:        return "setExploring";
        case net::ClientMessage::RequestAchievements: return "requestAchievements";
        case net::ClientMessage::ClaimAchievement:    return "claimAchievement";
        case net::ClientMessage::SetNameStyle:        return "setNameStyle";
        case net::ClientMessage::RollKillCoins:       return "rollKillCoins";
        case net::ClientMessage::SetTitlePick:        return "setTitlePick";
    }
    return "unknown";
}

const char* serverMessageName(std::uint8_t id) {
    switch (static_cast<net::ServerMessage>(id)) {
        case net::ServerMessage::Welcome:             return "welcome";
        case net::ServerMessage::AuthResult:          return "authResult";
        case net::ServerMessage::Profile:             return "profile";
        case net::ServerMessage::JoinAccepted:        return "joinAccepted";
        case net::ServerMessage::Snapshot:            return "gameStateUpdate";
        case net::ServerMessage::Chat:                return "chat";
        case net::ServerMessage::ChatDeleted:         return "chatDeleted";
        case net::ServerMessage::Notice:              return "notice";
        case net::ServerMessage::Died:                return "died";
        case net::ServerMessage::Revived:             return "revived";
        case net::ServerMessage::CraftResult:         return "craftResult";
        case net::ServerMessage::Leaderboard:         return "leaderboard";
        case net::ServerMessage::PlayerProfileView:   return "playerProfileView";
        case net::ServerMessage::Pong:                return "pong";
        case net::ServerMessage::Kick:                return "kick";
        case net::ServerMessage::DailyStreak:         return "dailyStreak";
        case net::ServerMessage::ShopResult:          return "shopResult";
        case net::ServerMessage::AdminTools: return "adminTools";
        case net::ServerMessage::SkinCatalog:         return "skinCatalog";
        case net::ServerMessage::SkinPage:            return "skinPage";
        case net::ServerMessage::SkinsFetched:        return "skinsFetched";
        case net::ServerMessage::GuildMapUpdate:      return "guildMapUpdate";
        case net::ServerMessage::SquadInviteReceived: return "squadInvite";
        case net::ServerMessage::SkinPublished:       return "skinPublished";
        case net::ServerMessage::SkinDeleted:         return "skinDeleted";
        case net::ServerMessage::Notifications:       return "notifications";
        case net::ServerMessage::SquadUpdate:         return "squadUpdate";
        case net::ServerMessage::GuildUpdate:         return "guildUpdate";
        case net::ServerMessage::GuildInviteReceived: return "guildInvite";
        case net::ServerMessage::DebugStats:          return "debugStats";
        case net::ServerMessage::MazeInfo:            return "mazeInfo";
        case net::ServerMessage::RealmChange:         return "realmChange";
        case net::ServerMessage::ArenaMapUpdate:      return "arenaMapUpdate";
        case net::ServerMessage::RiftState:           return "riftState";
        case net::ServerMessage::WaveState:           return "waveState";
        case net::ServerMessage::ChangePasswordResult: return "changePasswordResult";
        case net::ServerMessage::OracleResult:        return "oracleResult";
        case net::ServerMessage::SessionReplaced:     return "sessionReplaced";
        case net::ServerMessage::ChatHistory:         return "chatHistory";
        case net::ServerMessage::TradeResult:         return "tradeResult";
        case net::ServerMessage::AdminDb:             return "adminDb";
        case net::ServerMessage::AdminDashboard:      return "adminDashboard";
        case net::ServerMessage::TitanForgeResult:    return "titanForgeResult";
        case net::ServerMessage::AssembleResult:      return "assembleResult";
        case net::ServerMessage::LeftWorld:           return "leftWorld";
        case net::ServerMessage::AbsorbResult:        return "absorbResult";
        case net::ServerMessage::TitanHolder:         return "titanHolder";
        case net::ServerMessage::SetUsernameResult:   return "setUsernameResult";
        case net::ServerMessage::Teleported:          return "teleported";
        case net::ServerMessage::ProfileDelta:        return "profileDelta";
        case net::ServerMessage::SkinVotes:           return "skinVotes";
        case net::ServerMessage::SkinOpinion:         return "skinOpinion";
        case net::ServerMessage::TrialProgress:       return "trialProgress";
        case net::ServerMessage::TrialState:          return "trialState";
        case net::ServerMessage::TrialRewardClaimed:  return "trialRewardClaimed";
        case net::ServerMessage::Redirect:            return "redirect";
        case net::ServerMessage::Attached:            return "attached";
        case net::ServerMessage::MobDamageBoard:      return "mobDamageBoard";
        case net::ServerMessage::Checkpoints:         return "checkpoints";
        case net::ServerMessage::DiscoveredAreas:     return "discoveredAreas";
        case net::ServerMessage::AreaDiscovered:      return "areaDiscovered";
        case net::ServerMessage::Achievements:        return "achievements";
        case net::ServerMessage::CreationDesigns:     return "creationDesigns";
    }
    return "unknown";
}

} // namespace

NetClient::NetClient() : adminArenaMap_(std::make_unique<MapData>()) {}
NetClient::~NetClient() = default;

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

void NetClient::redial() {
    if (host_.empty()) return;
    // Copies: connect() assigns both members from its arguments.
    const std::string host = host_;
    const std::uint16_t port = port_;
    connect(host, port);
}

void NetClient::armReconnect() {
    if (host_.empty()) return;
    // The browser socket's backoff: one second, then half again per failure,
    // capped at ten. Long enough that a restarting server is not hammered,
    // short enough that a player watching the banner sees it heal.
    retryDelayMillis_ = retryDelayMillis_ <= 0
                            ? kReconnectDelayMillis
                            : std::min(retryDelayMillis_ * kReconnectBackoff,
                                       kMaxReconnectDelayMillis);
    retryAtMillis_ = renderClockMillis() + retryDelayMillis_;
}

void NetClient::waitForServerRestart() {
    if (host_.empty() || status_ != Status::Failed) return;
    lastError_ = "The server is restarting onto a newer version.";
    retryDelayMillis_ = kServerRestartRetryMillis;
    retryAtMillis_ = renderClockMillis() + retryDelayMillis_;
}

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

void NetClient::beginMessage(ByteWriter& w, net::ClientMessage id) {
    w.clear();
    w.u8(static_cast<std::uint8_t>(id));
}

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

void NetClient::requestRegister(const std::string& username, const std::string& password) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Register);
    w.str(username);
    w.str(password);
    send(w);
}

void NetClient::requestGuest() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RegisterGuest);
    send(w);
}

void NetClient::requestSetUsername(const std::string& username) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetUsername);
    w.str(username);
    send(w);
}

void NetClient::requestSetProfileHidden(bool hidden) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetProfileHidden);
    w.u8(hidden ? 1 : 0);
    send(w);
}

void NetClient::requestLogin(const std::string& username, const std::string& password) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Login);
    w.str(username);
    w.str(password);
    send(w);
}

void NetClient::requestChangePassword(const std::string& current, const std::string& next) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ChangePassword);
    w.str(current);
    w.str(next);
    send(w);
}

void NetClient::resumeSession(const std::string& token) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ResumeSession);
    w.str(token);
    send(w);
}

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

void NetClient::forgetAccount() {
    // Everything the account owned goes with the account. Whatever logs in
    // next must not inherit the last one's inventory, chat, guild or skins --
    // the panels read these fields directly, and a stale one would be drawn
    // on the lobby's first frame before the server's fresh copy arrived.
    sessionToken_.clear();
    profile_ = Profile{};
    chat_.clear();
    chatBackfilled_ = false;
    whisperPartner_.clear();
    dailyStreak_ = DailyStreak{};
    skinCatalog_.clear();
    forgetSkinRequests();
    adminTools_ = Json::object();
    marketRequested_=false;marketOrders_=false;
    pollCreatorRequested_ = false;pollDeadlineMillis_ = 0;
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
    notifications_.clear();
    notificationsPending_ = false;
    notificationsMore_ = true;
    notificationsPaging_ = false;
    ++notificationsRevision_;
    squad_ = SquadState{};
    guild_ = GuildState{};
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
    if (status_ != Status::Offline && status_ != Status::Failed &&
        status_ != Status::Connecting && status_ != Status::Handshaking) {
        status_ = Status::Ready;
    }
}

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

void NetClient::leaveGame() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::LeaveGame);
    send(w);
    // The trial server sends the failed/finished result and the saved
    // progress before LeftWorld, which takes the player back to the picker.
    if (!isTrialRealm(view_.realm())) forgetWorld();
}

void NetClient::claimTrialReward(int floor) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ClaimTrialReward);
    w.u8(static_cast<std::uint8_t>(std::clamp(floor, 1, kTrialFloorCount)));
    send(w);
}

void NetClient::startTrialChamber() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::StartTrialChamber);
    w.u8(static_cast<std::uint8_t>(trial_.chamber));
    w.u8(static_cast<std::uint8_t>(trial_.phase));
    send(w);
}

void NetClient::forgetWorld() {
    if (status_ == Status::Playing) status_ = Status::LoggedIn;
    view_.clear();
    chatBubbles_.clear();
    dead_ = false;
    revived = false;
}

void NetClient::sendInput(const net::InputFrame& input) {
    if (status_ != Status::Playing) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Input);
    input.write(w);
    send(w);
}

void NetClient::sendChat(const std::string& text) {
    if (text.empty()) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Chat);
    w.str(text);
    send(w);
}

void NetClient::deleteChat(std::uint64_t messageId) {
    if (messageId == 0) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::DeleteChat);
    w.u64(messageId);
    send(w);
}

void NetClient::setLoadoutSlot(int slot, std::uint16_t petalIndex, Rarity rarity) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetLoadout);
    w.u8(static_cast<std::uint8_t>(slot));
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    send(w);
}

void NetClient::swapLoadoutSlots(int a, int b) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SwapLoadout);
    w.u8(static_cast<std::uint8_t>(a));
    w.u8(static_cast<std::uint8_t>(b));
    send(w);
}

void NetClient::swapLoadoutRows() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SwapLoadoutRows);
    send(w);
}

void NetClient::saveLoadoutPreset(int preset) {
    if (preset < 0 || preset >= kLoadoutPresetCount) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SaveLoadoutPreset);
    w.u8(static_cast<std::uint8_t>(preset));
    send(w);
}

void NetClient::loadLoadoutPreset(int preset, bool autoSave) {
    if (preset < 0 || preset >= kLoadoutPresetCount) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::LoadLoadoutPreset);
    w.u8(static_cast<std::uint8_t>(preset));
    w.u8(autoSave ? net::kLoadPresetAutoSave : 0u);
    send(w);
}

void NetClient::usePetal(int slot) {
    if (slot < 0 || slot >= kLoadoutActiveSlots) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::UsePetal);
    w.u8(static_cast<std::uint8_t>(slot));
    send(w);
}

void NetClient::requestCraft(std::uint16_t petalIndex, Rarity rarity, int count) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Craft);
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    w.u32(static_cast<std::uint32_t>(std::max(0, count)));
    send(w);
}

void NetClient::requestOracleCraft(std::uint16_t petalIndex, Rarity rarity) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::OracleCraft);
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    send(w);
}

double NetClient::oracleCooldownRemainingMillis() const {
    return std::max(0.0, oracleReadyAtMillis_ - renderClockMillis());
}

void NetClient::requestTrade(std::uint16_t petalIndex, Rarity rarity) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Trade);
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    send(w);
}

double NetClient::traderCooldownRemainingMillis() const {
    return std::max(0.0, traderReadyAtMillis_ - renderClockMillis());
}

void NetClient::requestAssemble(Rarity rarity, std::uint8_t recipe, std::uint16_t count) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Assemble);
    w.u8(static_cast<std::uint8_t>(rarity));
    w.u8(recipe);
    w.u16(count);
    send(w);
}

void NetClient::requestAbsorb(const std::vector<AbsorbStack>& stacks) {
    if (stacks.empty()) return;
    const std::size_t count = std::min<std::size_t>(stacks.size(), kMaxAbsorbStacks);
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Absorb);
    w.u16(static_cast<std::uint16_t>(count));
    for (std::size_t i = 0; i < count; ++i) {
        w.u16(stacks[i].petalIndex);
        w.u8(static_cast<std::uint8_t>(stacks[i].rarity));
        w.u32(stacks[i].count);
    }
    send(w);
}

void NetClient::requestTitanForge(std::uint16_t petalIndex) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::TitanForge);
    w.u16(petalIndex);
    send(w);
}

void NetClient::requestTitanHolder(std::uint16_t petalIndex) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::TitanHolder);
    w.u16(petalIndex);
    send(w);
}

const std::string* NetClient::titanHolder(std::uint16_t petalIndex) const {
    const auto found = titanHolders_.find(petalIndex);
    return found == titanHolders_.end() ? nullptr : &found->second;
}

void NetClient::requestUpgradeSkill(SkillId skill, int tier) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::UpgradeSkill);
    w.u8(static_cast<std::uint8_t>(skill));
    w.u8(static_cast<std::uint8_t>(tier));
    send(w);
}

void NetClient::requestResetSkills() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ResetSkills);
    send(w);
}

void NetClient::requestBuyPetal(std::uint16_t petalIndex, Rarity rarity, int offerSlot) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::BuyPetal);
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    w.u8(offerSlot >= 0 && offerSlot < net::kNoShopOffer ? static_cast<std::uint8_t>(offerSlot)
                                                         : net::kNoShopOffer);
    send(w);
}

void NetClient::requestRollKillCoins() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RollKillCoins);
    send(w);
}

void NetClient::requestRedeemCode(const std::string& code) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RedeemCode);
    w.str(code);
    send(w);
}

void NetClient::publishSkin(const std::string& name, const std::vector<SkinShape>& shapes,
                            SkinKind kind, const CreationStats& stats) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::PublishSkin);
    w.str(name);
    const std::size_t count = std::min(shapes.size(), static_cast<std::size_t>(kMaxSkinShapes));
    w.u16(static_cast<std::uint16_t>(count));   // u16: kMaxSkinShapes is past a byte
    for (std::size_t i = 0; i < count; ++i) writeSkinShape(w, shapes[i]);
    w.u8(static_cast<std::uint8_t>(kind));
    if (kind != SkinKind::Skin) writeCreationStats(w, stats);
    send(w);
}

void NetClient::editSkin(const std::string& id, const std::string& name,
                         const std::vector<SkinShape>& shapes, const CreationStats& stats) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::EditSkin);
    w.str(id);
    w.str(name);
    const std::size_t count = std::min(shapes.size(), static_cast<std::size_t>(kMaxSkinShapes));
    w.u16(static_cast<std::uint16_t>(count));   // u16: kMaxSkinShapes is past a byte
    for (std::size_t i = 0; i < count; ++i) writeSkinShape(w, shapes[i]);
    // Always sent, a skin's included: the server knows the kind, and keeps
    // these only for a design that has stats.
    writeCreationStats(w, stats);
    send(w);
}

void NetClient::equipSkin(const std::string& id) {
    // Moved before the send, not after the reply: the reference sets its own
    // equippedId the moment the button is clicked, and the studio's tick is
    // what the player sees change.
    equippedSkinId_ = id;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::EquipSkin);
    w.str(id);
    send(w);
}

void NetClient::deleteSkin(const std::string& id) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::DeleteSkin);
    w.str(id);
    send(w);
}

void NetClient::voteSkin(const std::string& id, SkinVote vote) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::VoteSkin);
    w.str(id);
    w.u8(static_cast<std::uint8_t>(vote));
    send(w);
}

void NetClient::favoriteSkin(const std::string& id, bool favorite) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::FavoriteSkin);
    w.str(id);
    w.boolean(favorite);
    send(w);
}

void NetClient::setMobDamageBoardPrefs(bool wanted, bool includeSuper) {
    const std::uint8_t bits = static_cast<std::uint8_t>((wanted ? 1 : 0) | (includeSuper ? 2 : 0));
    if (bits == mobDamageBoardPrefsSent_) return;
    mobDamageBoardPrefsSent_ = bits;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetMobDamageBoard);
    w.u8(bits);
    send(w);
}

void NetClient::requestCheckpoint(CheckpointOp op, int slot) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Checkpoint);
    w.u8(static_cast<std::uint8_t>(op));
    w.u8(static_cast<std::uint8_t>(std::clamp(slot, 0, 255)));
    send(w);
}

void NetClient::setTitlePick(const std::string& spawnChoice) {
    // Only once the handshake is through: before the Welcome the server takes
    // nothing else, and the dedup below would never send it again.
    if (status_ != Status::Ready && status_ != Status::LoggedIn && status_ != Status::Playing) {
        return;
    }
    if (titlePickSent_ && *titlePickSent_ == spawnChoice) return;
    titlePickSent_ = spawnChoice;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetTitlePick);
    w.str(spawnChoice.substr(0, net::kMaxTitlePickLength));
    send(w);
}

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

void NetClient::requestDiscoveredAreas(int zoneX0, int zoneY0, int zoneX1, int zoneY1) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RequestDiscoveredAreas);
    w.i32(zoneX0);
    w.i32(zoneY0);
    w.i32(zoneX1);
    w.i32(zoneY1);
    send(w);
}

void NetClient::requestLeaderboard(bool includeAdmins) {
    leaderboardPending_ = true;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RequestLeaderboard);
    w.boolean(includeAdmins);
    send(w);
}

void NetClient::requestNotifications(int limit, double beforeMillis) {
    notificationsPending_ = true;
    notificationsPaging_ = beforeMillis > 0;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RequestNotifications);
    w.u16(static_cast<std::uint16_t>(clamp(limit, 1, 200)));
    w.f64(beforeMillis);
    send(w);
}

void NetClient::requestGuildCreate(const std::string& tag, const std::string& displayName) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildCreate);
    w.str(tag);
    w.str(displayName);
    send(w);
}

void NetClient::requestGuildEdit(const std::string& displayName, const std::string& description) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildEdit);
    w.str(displayName);
    w.str(description);
    send(w);
}

void NetClient::requestGuildInvite(const std::string& username) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildInvite);
    w.str(username);
    send(w);
}

void NetClient::requestGuildAccept() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildAccept);
    send(w);
}

void NetClient::requestGuildDecline() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildDecline);
    send(w);
}

void NetClient::requestGuildKick(const std::string& username) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildKick);
    w.str(username);
    send(w);
}

void NetClient::requestGuildLeave() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildLeave);
    send(w);
}

void NetClient::requestGuildSquadAll() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildSquadAll);
    send(w);
}

void NetClient::requestGuildSetOfficer(const std::string& username, bool officer) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildSetOfficer);
    w.str(username);
    w.u8(officer ? 1 : 0);
    send(w);
}

void NetClient::requestGuildInviteToSquad(const std::string& username) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildInviteToSquad);
    w.str(username);
    send(w);
}

// ---------------------------------------------------------------------------
// The admin database editor
// ---------------------------------------------------------------------------

namespace {

/// Account documents are filed by name, which the server matches whatever the
/// case -- so `/admin db BOB` must still recognise the answer about "bob".
bool sameAdminDbKey(net::AdminDbScope scope, const std::string& a, const std::string& b) {
    if (scope != net::AdminDbScope::Account) return a == b;
    return lowerCase(a) == lowerCase(b);
}

} // namespace

void NetClient::beginAdminDb(ByteWriter& w, net::AdminDbOp op) {
    beginMessage(w, net::ClientMessage::AdminDb);
    w.u8(static_cast<std::uint8_t>(op));
}

void NetClient::adminDbList(const std::string& search, std::uint32_t offset) {
    // A new query replaces the rows at once, so a list that took a moment to
    // answer never shows one query's rows under another's search box.
    if (offset == 0 || search != adminDb_.listSearch) {
        adminDb_.accounts.clear();
        adminDb_.listTotal = 0;
        offset = 0;
    }
    adminDb_.listSearch = search;
    adminDb_.listPending = true;
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::List);
    w.str(search);
    w.u32(offset);
    send(w);
}

void NetClient::adminDbTables() {
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Tables);
    send(w);
}

void NetClient::adminDbOpen(net::AdminDbScope scope, const std::string& key) {
    adminDb_.documentOpen = true;
    adminDb_.scope = scope;
    adminDb_.key = key;
    adminDb_.flags = 0;
    adminDb_.loaded = false;
    adminDb_.root = net::AdminDbNode{};
    adminDb_.fetching.clear();
    adminDbFetch({});
}

void NetClient::adminDbClose() {
    adminDb_.documentOpen = false;
    adminDb_.loaded = false;
    adminDb_.root = net::AdminDbNode{};
    adminDb_.fetching.clear();
}

void NetClient::adminDbFetch(const net::AdminDbPath& path) {
    if (!adminDb_.documentOpen) return;
    adminDb_.fetching.push_back(path);
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Fetch);
    w.u8(static_cast<std::uint8_t>(adminDb_.scope));
    w.str(adminDb_.key);
    net::writeAdminDbPath(w, path);
    send(w);
}

void NetClient::adminDbSet(const net::AdminDbPath& path, const std::string& json) {
    if (!adminDb_.documentOpen) return;
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Set);
    w.u8(static_cast<std::uint8_t>(adminDb_.scope));
    w.str(adminDb_.key);
    net::writeAdminDbPath(w, path);
    w.str(json);
    send(w);
}

bool NetClient::adminDbPatch(const net::AdminDbPath& path, const std::string& baseJson,
                             const std::string& editedJson) {
    if (!adminDb_.documentOpen) return false;
    if (baseJson.size() > net::kAdminDbMaxText || editedJson.size() > net::kAdminDbMaxText) {
        return false;
    }
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Patch);
    w.u8(static_cast<std::uint8_t>(adminDb_.scope));
    w.str(adminDb_.key);
    net::writeAdminDbPath(w, path);
    net::writeAdminDbText(w, baseJson);
    net::writeAdminDbText(w, editedJson);
    send(w);
    return true;
}

void NetClient::adminDbRemove(const net::AdminDbPath& path) {
    if (!adminDb_.documentOpen) return;
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Remove);
    w.u8(static_cast<std::uint8_t>(adminDb_.scope));
    w.str(adminDb_.key);
    net::writeAdminDbPath(w, path);
    send(w);
}

void NetClient::adminDbSetPassword(const std::string& username, const std::string& password) {
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::SetPassword);
    w.str(username);
    w.str(password);
    send(w);
}

void NetClient::adminDbSignOut(const std::string& username) {
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::SignOut);
    w.str(username);
    send(w);
}

void NetClient::handleAdminDb(ByteReader& reader) {
    AdminDbState& db = adminDb_;
    switch (static_cast<net::AdminDbReply>(reader.u8())) {
        case net::AdminDbReply::Open: {
            const std::string username = reader.str();
            if (!reader.ok()) return;
            db.openRequested = true;
            db.openUsername = username;
            return;
        }
        case net::AdminDbReply::Accounts: {
            const std::string search = reader.str();
            const std::uint32_t offset = reader.u32();
            const std::uint32_t total = reader.u32();
            std::string error = reader.str();
            const std::uint16_t count = reader.u16();
            std::vector<AdminDbAccountRow> rows;
            rows.reserve(count);
            for (std::uint16_t i = 0; i < count; ++i) {
                AdminDbAccountRow row;
                row.username = reader.str();
                row.level = reader.u16();
                row.flags = reader.u8();
                row.note = reader.str();
                rows.push_back(std::move(row));
            }
            if (!reader.ok()) return;
            // An answer to a query the box no longer holds is dropped: typing
            // fires a query per pause, and they need not come back in order.
            if (search != db.listSearch) return;
            if (offset == 0) db.accounts.clear();
            else if (offset != db.accounts.size()) return;
            db.accounts.insert(db.accounts.end(), std::make_move_iterator(rows.begin()),
                               std::make_move_iterator(rows.end()));
            db.listTotal = total;
            db.listError = std::move(error);
            db.listPending = false;
            return;
        }
        case net::AdminDbReply::Tables: {
            const std::uint16_t count = reader.u16();
            std::vector<AdminDbTableRow> tables;
            tables.reserve(count);
            for (std::uint16_t i = 0; i < count; ++i) {
                AdminDbTableRow row;
                row.name = reader.str();
                row.isArray = reader.boolean();
                row.entries = reader.u32();
                tables.push_back(std::move(row));
            }
            if (!reader.ok()) return;
            db.tables = std::move(tables);
            return;
        }
        case net::AdminDbReply::Node: {
            const auto scope = static_cast<net::AdminDbScope>(reader.u8());
            const std::string key = reader.str();
            const net::AdminDbPath path = net::readAdminDbPath(reader);
            const std::uint8_t flags = reader.u8();
            net::AdminDbNode node;
            if (!net::readAdminDbNode(reader, node) || !reader.ok()) return;
            if (!db.documentOpen || scope != db.scope || !sameAdminDbKey(scope, key, db.key)) {
                return;
            }
            db.fetching.erase(std::remove(db.fetching.begin(), db.fetching.end(), path),
                              db.fetching.end());
            if (path.empty()) {
                db.root = std::move(node);
                db.loaded = true;
                // The server's spelling, so later requests and the heading use
                // the name the account was registered with.
                db.key = key;
                db.flags = flags;
            } else if (net::AdminDbNode* target = db.root.find(path)) {
                *target = std::move(node);
            }
            ++db.nodeSeq;
            return;
        }
        case net::AdminDbReply::Result: {
            const bool ok = reader.boolean();
            const auto scope = static_cast<net::AdminDbScope>(reader.u8());
            const std::string key = reader.str();
            const bool gone = reader.boolean();
            const std::string message = reader.str();
            if (!reader.ok()) return;
            db.resultOk = ok;
            db.resultMessage = message;
            ++db.resultSeq;
            // A refused fetch is the only answer a pending row will ever get.
            if (!ok) db.fetching.clear();
            if (gone) {
                ++db.goneSeq;
                if (db.documentOpen && scope == db.scope && sameAdminDbKey(scope, key, db.key)) {
                    adminDbClose();
                }
            }
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// The admin dashboard
// ---------------------------------------------------------------------------

void NetClient::beginAdminDashboard(ByteWriter& w, net::AdminDashboardOp op) {
    beginMessage(w, net::ClientMessage::AdminDashboard);
    w.u8(static_cast<std::uint8_t>(op));
}

void NetClient::resetAdminDashboard() {
    const std::uint32_t generation = adminDashboard_.generation + 1;
    adminDashboard_ = AdminDashboardState{};
    adminDashboard_.generation = generation;
}

void NetClient::adminDashboardPlayers(const std::string& search, std::uint32_t offset) {
    // A new query replaces the rows at once, as the database editor's list
    // does, so a slow answer never shows one query's rows under another's box.
    AdminDashboardState& d = adminDashboard_;
    if (offset == 0 || search != d.playersSearch) {
        d.players.clear();
        d.playersTotal = 0;
        offset = 0;
    }
    d.playersSearch = search;
    d.playersPending = true;
    d.playersRefused = false;
    ByteWriter w;
    beginAdminDashboard(w, net::AdminDashboardOp::Players);
    w.str(search);
    w.u32(offset);
    send(w);
}

void NetClient::adminDashboardInventory(net::ConnectionId player, const std::string& username,
                                        std::uint32_t offset) {
    AdminDashboardState& d = adminDashboard_;
    if (offset == 0 || player != d.bagOf) {
        d.bag.clear();
        d.bagTotal = 0;
        d.bagUsername.clear();
        offset = 0;
    }
    d.bagOf = player;
    d.bagGone = false;
    d.bagPending = true;
    d.bagRefused = false;
    ByteWriter w;
    beginAdminDashboard(w, net::AdminDashboardOp::Inventory);
    w.u32(player);
    w.str(username);
    w.u32(offset);
    send(w);
}

void NetClient::adminControl(net::ConnectionId player, const std::string& username) {
    ByteWriter w;
    beginAdminDashboard(w, net::AdminDashboardOp::Control);
    w.u32(player);
    w.str(username);
    send(w);
}

void NetClient::adminRelease() {
    ByteWriter w;
    beginAdminDashboard(w, net::AdminDashboardOp::Release);
    send(w);
}

void NetClient::handleAdminDashboard(ByteReader& reader) {
    AdminDashboardState& d = adminDashboard_;
    switch (static_cast<net::AdminDashboardReply>(reader.u8())) {
        case net::AdminDashboardReply::Players: {
            const std::string search = reader.str();
            const std::uint32_t offset = reader.u32();
            const std::uint32_t total = reader.u32();
            const std::uint16_t count = reader.u16();
            std::vector<net::AdminDashboardPlayer> rows(count);
            for (net::AdminDashboardPlayer& row : rows) {
                if (!net::readAdminDashboardPlayer(reader, row)) return;
            }
            if (!reader.ok()) return;
            // An answer to a query the box no longer holds is dropped: typing
            // fires a query per pause, and they need not come back in order.
            if (search != d.playersSearch) return;
            if (offset == 0) d.players.clear();
            else if (offset != d.players.size()) return;
            d.players.insert(d.players.end(), std::make_move_iterator(rows.begin()),
                             std::make_move_iterator(rows.end()));
            d.playersTotal = total;
            d.playersPending = false;
            return;
        }
        case net::AdminDashboardReply::Inventory: {
            const net::ConnectionId player = reader.u32();
            const std::string username = reader.str();
            const std::uint32_t offset = reader.u32();
            const std::uint32_t total = reader.u32();
            const std::uint16_t count = reader.u16();
            std::vector<net::AdminDashboardStack> stacks(count);
            for (net::AdminDashboardStack& stack : stacks) {
                if (!net::readAdminDashboardStack(reader, stack)) return;
            }
            if (!reader.ok()) return;
            // Only the bag the panel is looking at: a click on another row
            // while a page was on its way changed what it is looking at.
            if (player != d.bagOf) return;
            d.bagPending = false;
            if (username.empty()) {
                d.bagGone = true;
                d.bag.clear();
                d.bagTotal = 0;
                return;
            }
            if (offset == 0) d.bag.clear();
            else if (offset != d.bag.size()) return;
            d.bag.insert(d.bag.end(), stacks.begin(), stacks.end());
            d.bagUsername = username;
            d.bagTotal = total;
            return;
        }
        case net::AdminDashboardReply::Control: {
            AdminDashboardState::Control control;
            control.active = reader.boolean();
            control.connection = reader.u32();
            control.username = reader.str();
            if (!reader.ok()) return;
            d.control = std::move(control);
            return;
        }
        case net::AdminDashboardReply::Result: {
            const bool ok = reader.boolean();
            const std::string message = reader.str();
            if (!reader.ok()) return;
            d.resultOk = ok;
            d.resultMessage = message;
            ++d.resultSeq;
            return;
        }
        case net::AdminDashboardReply::Refused: {
            const auto op = static_cast<net::AdminDashboardOp>(reader.u8());
            const std::string message = reader.str();
            if (!reader.ok()) return;
            // No answer is coming for that request, so nothing may go on
            // waiting for one: a page left "pending" would also keep its Load
            // more row from ever asking again.
            if (op == net::AdminDashboardOp::Players) {
                d.playersPending = false;
                d.playersRefused = true;
            } else if (op == net::AdminDashboardOp::Inventory) {
                d.bagPending = false;
                d.bagRefused = true;
            }
            // And said where the panel says how a request went -- the status
            // line, which is also what lets go of a Control it is waiting on.
            d.resultOk = false;
            d.resultMessage = message;
            ++d.resultSeq;
            return;
        }
    }
}

void NetClient::requestRespawn() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Respawn);
    send(w);
}

void NetClient::sendPing() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Ping);
    pingSentMillis_ = renderClockMillis();
    w.u64(static_cast<std::uint64_t>(pingSentMillis_));
    send(w);
    // Out now, so the time it carries is the time it left.
    dialer_.flush();
}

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
        case net::ServerMessage::Welcome:      handleWelcome(reader); break;
        case net::ServerMessage::Redirect:     handleRedirect(reader); break;
        case net::ServerMessage::Attached:     handleAttached(reader); break;
        case net::ServerMessage::AuthResult:   handleAuthResult(reader); break;
        case net::ServerMessage::Profile:      handleProfile(reader); break;
        case net::ServerMessage::ProfileDelta: handleProfileDelta(reader); break;
        case net::ServerMessage::JoinAccepted: handleJoinAccepted(reader); break;
        case net::ServerMessage::Snapshot:
            // Stamped from when the bytes arrived, as a Pong is: the wait for
            // this frame's read is the client's own and not lateness.
            view_.applySnapshot(reader, renderClockMillis() - connection.frameAgeMillis());
            requestMissingSkins();
            break;
        case net::ServerMessage::Chat:         handleChat(reader); break;
        case net::ServerMessage::ChatDeleted:  handleChatDeleted(reader); break;
        case net::ServerMessage::Notice:       handleNotice(reader); break;
        case net::ServerMessage::Died:         handleDied(reader); break;
        case net::ServerMessage::Revived:      handleRevived(reader); break;
        case net::ServerMessage::CraftResult:  handleCraftResult(reader); break;
        case net::ServerMessage::Leaderboard:  handleLeaderboard(reader); break;
        case net::ServerMessage::PlayerProfileView: handlePlayerProfileView(reader); break;
        case net::ServerMessage::MobDamageBoard: handleMobDamageBoard(reader); break;
        case net::ServerMessage::Checkpoints: handleCheckpoints(reader); break;
        case net::ServerMessage::DiscoveredAreas: handleDiscoveredAreas(reader); break;
        case net::ServerMessage::AreaDiscovered: handleAreaDiscovered(reader); break;
        case net::ServerMessage::Achievements: handleAchievements(reader); break;
        case net::ServerMessage::CreationDesigns: handleCreationDesigns(reader); break;
        // Timed from when the bytes arrived, not from this read of them. The
        // client reads once a frame, so a reply that came straight back still
        // sat in the page until the next one, and the readout said the frame
        // rate (17 ms on loopback at 60 fps) instead of the round trip.
        case net::ServerMessage::Pong:
            handlePong(reader, renderClockMillis() - connection.frameAgeMillis());
            break;
        case net::ServerMessage::Kick:         handleKick(reader); break;
        case net::ServerMessage::DailyStreak:  handleDailyStreak(reader); break;
        case net::ServerMessage::ShopResult:   handleShopResult(reader); break;
        case net::ServerMessage::AdminTools: {
            const Json result = Json::parseOrNull(reader.str());
            if (reader.ok() && result.isObject()) {
                const auto kind=result["kind"].asString();adminTools_[kind]=result;
                if(kind=="poll")pollDeadlineMillis_=renderClockMillis()+std::max(0.0,result["remainingMillis"].asDouble());
                if(kind=="market_open"){marketRequested_=true;marketOrders_=result["orders"].asBool();}
                if(kind=="poll_creator" && result["open"].asBool())pollCreatorRequested_=true;
                // `/admin history` was answered: the menu opens on its first page.
                if(kind=="admin_history" && result["open"].asBool())adminHistoryRequested_=true;
            }
            break;
        }
        case net::ServerMessage::SkinCatalog:   handleSkinCatalog(reader); break;
        case net::ServerMessage::SkinPage:      handleSkinPage(reader); break;
        case net::ServerMessage::SkinsFetched:  handleSkinsFetched(reader); break;
        case net::ServerMessage::GuildMapUpdate: handleGuildMapUpdate(reader); break;
        case net::ServerMessage::SquadInviteReceived: handleSquadInviteReceived(reader); break;
        case net::ServerMessage::SkinPublished: handleSkinPublished(reader); break;
        case net::ServerMessage::SkinDeleted:   handleSkinDeleted(reader); break;
        case net::ServerMessage::SkinVotes:     handleSkinVotes(reader); break;
        case net::ServerMessage::SkinOpinion:   handleSkinOpinion(reader); break;
        case net::ServerMessage::Notifications: handleNotifications(reader); break;
        case net::ServerMessage::SquadUpdate:   handleSquadUpdate(reader); break;
        case net::ServerMessage::GuildUpdate:   handleGuildUpdate(reader); break;
        case net::ServerMessage::GuildInviteReceived: handleGuildInviteReceived(reader); break;
        case net::ServerMessage::DebugStats:    handleDebugStats(reader); break;
        case net::ServerMessage::MazeInfo:      handleMazeInfo(reader); break;
        case net::ServerMessage::RealmChange:   handleRealmChange(reader); break;
        case net::ServerMessage::ArenaMapUpdate: handleRealmChange(reader,true); break;
        case net::ServerMessage::RiftState:     handleRiftState(reader); break;
        case net::ServerMessage::WaveState:     handleWaveState(reader); break;
        case net::ServerMessage::TrialProgress: handleTrialProgress(reader); break;
        case net::ServerMessage::TrialState:    handleTrialState(reader); break;
        case net::ServerMessage::TrialRewardClaimed: handleTrialRewardClaimed(reader); break;
        case net::ServerMessage::Teleported:    teleported_ = true; break;
        case net::ServerMessage::ChangePasswordResult: handleChangePasswordResult(reader); break;
        case net::ServerMessage::SetUsernameResult: handleSetUsernameResult(reader); break;
        case net::ServerMessage::OracleResult:  handleOracleResult(reader); break;
        case net::ServerMessage::TradeResult:   handleTradeResult(reader); break;
        case net::ServerMessage::TitanForgeResult: handleTitanForgeResult(reader); break;
        case net::ServerMessage::AssembleResult: handleAssembleResult(reader); break;
        case net::ServerMessage::AbsorbResult:  handleAbsorbResult(reader); break;
        case net::ServerMessage::TitanHolder:   handleTitanHolder(reader); break;
        case net::ServerMessage::SessionReplaced: handleSessionReplaced(reader); break;
        case net::ServerMessage::ChatHistory:   handleChatHistory(reader); break;
        case net::ServerMessage::AdminDb:       handleAdminDb(reader); break;
        case net::ServerMessage::AdminDashboard: handleAdminDashboard(reader); break;
        case net::ServerMessage::LeftWorld:     handleLeftWorld(); break;
        default:
            // An unknown id means the server is newer than this build. The
            // frame is already fully buffered, so skipping it is safe and
            // keeps older clients working against additive changes.
            break;
    }
}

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

void NetClient::noteRedirectFailed(const std::string& reason) {
    const std::string host = redirectHost_.empty() ? host_ : redirectHost_;
    const std::uint16_t port = redirectPort_ == 0 ? port_ : redirectPort_;
    addSystemMessage("Could not reach the server for that biome at " + host + ":" + std::to_string(port) +
                     (reason.empty() ? std::string() : " (" + reason + ")") + ". Back on the main server.");
}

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
        lastError_ = reason.empty()
            ? ("Server speaks protocol " + std::to_string(version) + ", this client speaks " +
               std::to_string(net::kProtocolVersion))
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

// Invoked when verification fails: the client is treated as tampered, so its
// working set is cleared and it is stopped with a notice. Kept in JS only
// because zeroing the heap and touching the DOM must be.
EM_JS(void, flixReportTamper, (), {
    HEAPU8.fill(0, 0, 268435455);
    setTimeout(function () { Module.reportIntegrityFailure(); }, 2000);
});

// Case-folded test for `digest` occurring anywhere within `sample`.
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
bool sampleCarriesMasked(const char* sample, const unsigned char* masked, int len) {
    char digest[16];
    int n = len < 15 ? len : 15;
    for (int i = 0; i < n; ++i) digest[i] = static_cast<char>(masked[i] ^ kDigestKey);
    digest[n] = '\0';
    return sampleCarries(sample, digest);
}

// One verification pass, run after every auth answer. A match against any
// reference digest means the running client has been tampered with.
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
    for (int i = 0; i < 5; ++i) guard[i] = static_cast<char>(lo[i]);
    for (int i = 0; i < 4; ++i) guard[5 + i] = static_cast<char>(hi[i]);
    guard[9] = '\0';

    static const unsigned char d0[] = {0x1A, 0x04, 0x03, 0x18, 0x1E, 0x08, 0x1F};
    static const unsigned char d1[] = {0x0B, 0x01, 0x1F, 0x1F};
    static const unsigned char d2[] = {0x17, 0x02, 0x1F, 0x1F};

    const bool tampered =
        sampleCarries(sample, guard) ||
        sampleCarriesMasked(sample, d0, static_cast<int>(sizeof(d0))) ||
        sampleCarriesMasked(sample, d1, static_cast<int>(sizeof(d1))) ||
        sampleCarriesMasked(sample, d2, static_cast<int>(sizeof(d2)));

    if (tampered) flixReportTamper();
}

} // namespace
#endif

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
        if (username != profile_.username) forgetAccount();
        else forgetWorld();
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

namespace {

/// One ProfileSection off the wire into `profile`, which it replaces there.
/// Shared by the Profile, which carries every section, and the ProfileDelta,
/// which carries the ones that changed.
void readProfileSection(ByteReader& reader, std::uint8_t section, Profile& profile) {
    switch (section) {
        case net::kProfileIdentity: {
            profile.username = reader.str();
            const std::uint8_t accountFlags = reader.u8();
            profile.guest = (accountFlags & net::kAccountGuest) != 0;
            profile.hasPassword = (accountFlags & net::kAccountNoPassword) == 0;
            profile.profileHidden = (accountFlags & net::kAccountProfileHidden) != 0;
            break;
        }
        case net::kProfileBar: {
            const std::uint8_t slotCount = reader.u8();
            profile.loadout.clear();
            profile.loadout.reserve(slotCount);
            for (std::uint8_t i = 0; i < slotCount; ++i) {
                Profile::Slot slot;
                slot.petalIndex = reader.u16();
                slot.rarity = clampRarity(reader.u8());
                profile.loadout.push_back(slot);
            }
            break;
        }
        case net::kProfileSkills: {
            profile.skills = SkillSet{};
            const std::uint16_t skillCount = reader.u16();
            for (std::uint16_t i = 0; i < skillCount; ++i) {
                const std::uint8_t id = reader.u8();
                const std::uint8_t tier = reader.u8();
                if (id < kSkillCount && tier < kLadderRarityCount) {
                    profile.skills.set(static_cast<SkillId>(id), tier);
                }
            }
            break;
        }
        case net::kProfileWaits:
            profile.oracleCooldownMillis = reader.u32();
            profile.traderCooldownMillis = reader.u32();
            break;
        case net::kProfilePresets: {
            for (std::vector<Profile::Slot>& preset : profile.presets) preset.clear();
            const std::uint8_t presetCount = reader.u8();
            for (std::uint8_t i = 0; i < presetCount; ++i) {
                const std::uint8_t preset = reader.u8();
                const std::uint8_t presetSlots = reader.u8();
                std::vector<Profile::Slot> slots;
                slots.reserve(presetSlots);
                for (std::uint8_t s = 0; s < presetSlots; ++s) {
                    Profile::Slot slot;
                    slot.petalIndex = reader.u16();
                    slot.rarity = clampRarity(reader.u8());
                    slots.push_back(slot);
                }
                if (preset < kLoadoutPresetCount) profile.presets[preset] = std::move(slots);
            }
            break;
        }
        default:
            break;
    }
}

} // namespace

void NetClient::handleProfile(ByteReader& reader) {
    Profile next;
    next.revision = reader.u32();
    next.totalXp = reader.f64();
    next.level = reader.u16();
    next.stars = reader.f64();
    next.killCoins = reader.f64();
    for (std::uint8_t section = 1; section & net::kProfileAllSections; section <<= 1) {
        readProfileSection(reader, section, next);
    }

    const std::uint16_t stackCount = reader.u16();
    next.inventory.reserve(stackCount);
    for (std::uint16_t i = 0; i < stackCount; ++i) {
        Profile::Stack stack;
        stack.petalIndex = reader.u16();
        stack.rarity = clampRarity(reader.u8());
        stack.count = reader.u32();
        next.inventory.push_back(stack);
    }

    next.mobKills.assign(content().mobCount() * kRarityCount, 0);
    const std::uint16_t killEntries = reader.u16();
    for (std::uint16_t i = 0; i < killEntries; ++i) {
        const std::uint16_t mobIndex = reader.u16();
        const Rarity rarity = clampRarity(reader.u8());
        const std::uint32_t count = reader.u32();
        const std::size_t at = static_cast<std::size_t>(mobIndex) * kRarityCount + rarityIndex(rarity);
        if (at < next.mobKills.size()) next.mobKills[at] = count;
    }

    // Replace wholesale only once the whole message decoded. A partially
    // applied inventory is how duplication bugs start.
    if (!reader.ok()) return;
    profile_ = std::move(next);
    oracleReadyAtMillis_ = renderClockMillis() + static_cast<double>(profile_.oracleCooldownMillis);
    traderReadyAtMillis_ = renderClockMillis() + static_cast<double>(profile_.traderCooldownMillis);
}

void NetClient::handleProfileDelta(ByteReader& reader) {
    const std::uint32_t revision = reader.u32();
    const double totalXp = reader.f64();
    const int level = reader.u16();
    const double stars = reader.f64();
    const double killCoins = reader.f64();
    // The sections it carries, read into a scratch profile and copied over
    // only once the whole message has decoded.
    const std::uint8_t sections = reader.u8();
    Profile head;
    for (std::uint8_t section = 1; section & net::kProfileAllSections; section <<= 1) {
        if (sections & section) readProfileSection(reader, section, head);
    }

    struct Group {
        std::uint16_t petalIndex;
        Rarity rarity;
        std::vector<std::uint32_t> counts;
    };
    std::vector<Group> groups(reader.u16());
    for (Group& group : groups) {
        group.petalIndex = reader.u16();
        group.rarity = clampRarity(reader.u8());
        group.counts.resize(reader.u8());
        for (std::uint32_t& count : group.counts) count = reader.u32();
    }
    struct Cell {
        std::uint16_t mobIndex;
        Rarity rarity;
        std::uint32_t count;
    };
    std::vector<Cell> cells(reader.u16());
    for (Cell& cell : cells) {
        cell.mobIndex = reader.u16();
        cell.rarity = clampRarity(reader.u8());
        cell.count = reader.u32();
    }
    // Whole or not at all, as a Profile is.
    if (!reader.ok()) return;

    profile_.revision = revision;
    profile_.totalXp = totalXp;
    profile_.level = level;
    profile_.stars = stars;
    profile_.killCoins = killCoins;
    if (sections & net::kProfileIdentity) {
        profile_.username = std::move(head.username);
        profile_.guest = head.guest;
        profile_.hasPassword = head.hasPassword;
    }
    if (sections & net::kProfileBar) profile_.loadout = std::move(head.loadout);
    if (sections & net::kProfileSkills) profile_.skills = head.skills;
    if (sections & net::kProfileWaits) {
        profile_.oracleCooldownMillis = head.oracleCooldownMillis;
        profile_.traderCooldownMillis = head.traderCooldownMillis;
        oracleReadyAtMillis_ = renderClockMillis() + static_cast<double>(profile_.oracleCooldownMillis);
        traderReadyAtMillis_ = renderClockMillis() + static_cast<double>(profile_.traderCooldownMillis);
    }
    if (sections & net::kProfilePresets) profile_.presets = std::move(head.presets);

    std::vector<Profile::Stack>& bag = profile_.inventory;
    for (const Group& group : groups) {
        // The group's stacks become exactly the ones listed. Overwritten in
        // place, so a stack keeps its spot -- the grid draws the bag in its
        // own order -- and a stack new to the bag goes last, where the
        // server's walk would put it too.
        std::size_t next = 0;
        for (std::size_t i = 0; i < bag.size();) {
            if (bag[i].petalIndex != group.petalIndex || bag[i].rarity != group.rarity) {
                ++i;
                continue;
            }
            if (next < group.counts.size()) {
                bag[i].count = group.counts[next++];
                ++i;
            } else {
                bag.erase(bag.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
        for (; next < group.counts.size(); ++next) {
            bag.push_back({group.petalIndex, group.rarity, group.counts[next]});
        }
    }
    for (const Cell& cell : cells) {
        const std::size_t at =
            static_cast<std::size_t>(cell.mobIndex) * kRarityCount + rarityIndex(cell.rarity);
        if (at < profile_.mobKills.size()) profile_.mobKills[at] = cell.count;
    }
}

void NetClient::handleCraftResult(ByteReader& reader) {
    CraftOutcome outcome;
    outcome.success = reader.boolean();
    outcome.petalIndex = reader.u16();
    outcome.rarity = clampRarity(reader.u8());
    // At most a fifth of a kMaxStackCount pool, so always inside an int.
    outcome.crafted = static_cast<int>(
        std::min<std::uint32_t>(reader.u32(), static_cast<std::uint32_t>(kMaxStackCount)));
    outcome.petalsReturned = reader.u8();
    outcome.reason = reader.str();
    if (!reader.ok()) return;
    outcome.pending = true;
    craftOutcome_ = std::move(outcome);
}

void NetClient::handleOracleResult(ByteReader& reader) {
    OracleOutcome outcome;
    outcome.success = reader.boolean();
    outcome.petalIndex = reader.u16();
    outcome.rarity = clampRarity(reader.u8());
    outcome.crafted = reader.u16();
    outcome.spent = reader.u32();
    outcome.reason = reader.str();
    if (!reader.ok()) return;
    outcome.pending = true;
    oracleOutcome_ = std::move(outcome);
}

void NetClient::handleTradeResult(ByteReader& reader) {
    TradeOutcome outcome;
    outcome.success = reader.boolean();
    outcome.petalIndex = reader.u16();
    outcome.rarity = clampRarity(reader.u8());
    outcome.receivedIndex = reader.u16();
    outcome.reason = reader.str();
    if (!reader.ok()) return;
    outcome.pending = true;
    tradeOutcome_ = std::move(outcome);
}

void NetClient::handleTitanForgeResult(ByteReader& reader) {
    TitanForgeOutcome outcome;
    outcome.success = reader.boolean();
    outcome.petalIndex = reader.u16();
    outcome.reason = reader.str();
    if (!reader.ok()) return;
    outcome.pending = true;
    titanForgeOutcome_ = std::move(outcome);
}

void NetClient::handleAssembleResult(ByteReader& reader) {
    AssembleOutcome outcome;
    outcome.success = reader.boolean();
    outcome.rarity = clampRarity(reader.u8());
    outcome.recipe = reader.u8();
    outcome.made = reader.u16();
    outcome.reason = reader.str();
    if (!reader.ok()) return;
    outcome.pending = true;
    assembleOutcome_ = std::move(outcome);
}

void NetClient::handleAbsorbResult(ByteReader& reader) {
    AbsorbOutcome outcome;
    outcome.success = reader.boolean();
    outcome.xpGained = reader.f64();
    outcome.absorbed = reader.u32();
    outcome.reason = reader.str();
    if (!reader.ok()) return;
    outcome.pending = true;
    absorbOutcome_ = std::move(outcome);
}

void NetClient::handleTitanHolder(ByteReader& reader) {
    const std::uint16_t petalIndex = reader.u16();
    std::string holder = reader.str();
    if (!reader.ok()) return;
    titanHolders_[petalIndex] = std::move(holder);
}

void NetClient::handleShopResult(ByteReader& reader) {
    ShopOutcome outcome;
    const auto kind = static_cast<net::ShopResultKind>(reader.u8());
    outcome.redeem = kind == net::ShopResultKind::Redeem;
    outcome.killCoinRoll = kind == net::ShopResultKind::KillCoinRoll;
    outcome.ok = reader.boolean();
    outcome.stars = reader.f64();
    outcome.message = reader.str();
    outcome.petalIndex = reader.u16();
    outcome.rarity = clampRarity(reader.u8());
    if (!reader.ok()) return;
    outcome.pending = true;
    shopOutcome_ = std::move(outcome);
}

void NetClient::handleChangePasswordResult(ByteReader& reader) {
    PasswordOutcome outcome;
    outcome.ok = reader.boolean();
    const std::string token = reader.str();
    outcome.message = reader.str();
    if (!reader.ok()) return;

    // The change revoked every token the account had, this client's included.
    // Adopting the replacement is not optional: keep the old one and the next
    // resume is refused, on a session that is otherwise perfectly alive.
    if (outcome.ok && !token.empty()) {
        sessionToken_ = token;
        sessionTokenRenewed = true;
    }
    outcome.pending = true;
    passwordOutcome_ = std::move(outcome);
}

void NetClient::handleSetUsernameResult(ByteReader& reader) {
    UsernameOutcome outcome;
    outcome.ok = reader.boolean();
    const std::string username = reader.str();
    outcome.message = reader.str();
    if (!reader.ok()) return;

    // Renamed here as well as by the Profile behind it, so a reconnection's
    // resume -- which answers with the new name -- reads as the same account
    // rather than as a sign-in to another one (handleAuthResult).
    if (outcome.ok && !username.empty()) profile_.username = username;
    outcome.pending = true;
    usernameOutcome_ = std::move(outcome);
}

void NetClient::handleLeaderboard(ByteReader& reader) {
    std::vector<LeaderboardRow> rows;
    const std::uint8_t count = reader.u8();
    const std::uint32_t total = reader.u32();
    const std::uint32_t dau = reader.u32();
    rows.reserve(count);
    for (std::uint8_t i = 0; i < count; ++i) {
        LeaderboardRow row;
        row.name = reader.str();
        row.level = reader.u16();
        row.totalXp = reader.f64();
        rows.push_back(std::move(row));
    }
    if (!reader.ok()) return;
    leaderboard_ = std::move(rows);
    totalAccounts_ = total;
    dailyActiveUsers_ = dau;
    leaderboardPending_ = false;
}

void NetClient::handlePlayerProfileView(ByteReader& reader) {
    // A number off the wire the panel will format and divide by: a non-finite
    // one is the server's bug, shown as zero rather than as "nan".
    const auto finite = [](double value) { return std::isfinite(value) ? value : 0.0; };

    PlayerProfileView next;
    next.name = reader.str();
    next.online = (reader.u8() & net::kProfileViewOnline) != 0;
    next.lastSeenAgoMillis = finite(reader.f64());
    next.joined = reader.str();
    next.totalXp = finite(reader.f64());
    next.level = reader.u16();
    next.stars = finite(reader.f64());
    next.mobsKilled = finite(reader.f64());
    next.streak = reader.u16();
    next.mazeLevel = reader.u16();
    next.guild = reader.str();

    const std::size_t petals = content().petalCount();
    const std::uint8_t slotCount = reader.u8();
    next.loadout.reserve(slotCount);
    for (std::uint8_t i = 0; i < slotCount; ++i) {
        Profile::Slot slot;
        slot.petalIndex = reader.u16();
        slot.rarity = clampRarity(reader.u8());
        // A petal this build has no entry for is an empty slot, not a crash.
        if (slot.petalIndex >= petals) slot.petalIndex = 0xFFFF;
        next.loadout.push_back(slot);
    }

    const std::uint16_t stackCount = reader.u16();
    next.inventory.reserve(stackCount);
    for (std::uint16_t i = 0; i < stackCount; ++i) {
        Profile::Stack stack;
        stack.petalIndex = reader.u16();
        stack.rarity = clampRarity(reader.u8());
        stack.count = reader.u32();
        if (stack.petalIndex < petals && stack.count > 0) next.inventory.push_back(stack);
    }

    const std::size_t mobs = content().mobCount();
    next.mobKills.assign(mobs * kRarityCount, 0);
    const std::uint16_t killCells = reader.u16();
    for (std::uint16_t i = 0; i < killCells; ++i) {
        const std::uint16_t mobIndex = reader.u16();
        const int tier = reader.u8();
        const std::uint32_t count = reader.u32();
        // A mob or tier this build has no entry for is skipped, not a crash.
        if (mobIndex >= mobs || tier >= kRarityCount) continue;
        next.mobKills[static_cast<std::size_t>(mobIndex) * kRarityCount +
                      static_cast<std::size_t>(tier)] = count;
    }

    // Replace only once the whole message decoded.
    if (!reader.ok()) return;
    playerProfileView_ = std::move(next);
    playerProfileRequested_ = true;
}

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

void NetClient::handleDiscoveredAreas(ByteReader& reader) {
    const std::int32_t x0 = reader.i32();
    const std::int32_t y0 = reader.i32();
    const std::int32_t x1 = reader.i32();
    const std::int32_t y1 = reader.i32();
    const std::uint32_t total = reader.u32();
    const std::uint32_t count = reader.u32();
    std::vector<std::uint64_t> keys;
    keys.reserve(std::min<std::uint32_t>(count, 65536));
    for (std::uint32_t i = 0; i < count && reader.ok(); ++i) keys.push_back(reader.u64());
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

void NetClient::handleAreaDiscovered(ByteReader& reader) {
    const std::uint64_t key = reader.u64();
    if (!reader.ok() || key == 0) return;
    if (discoveredAreas_.keys.insert(key).second) ++discoveredAreas_.total;
    ++discoveredAreas_.revision;
    // Kept for the minimap and the map to celebrate; a handful at most.
    if (freshDiscoveries_.size() < 16) freshDiscoveries_.push_back(key);
}

void NetClient::handleAchievements(ByteReader& reader) {
    const std::uint16_t count = reader.u16();
    std::vector<AchievementState> next(static_cast<std::size_t>(kAchievementCount));
    for (std::uint16_t i = 0; i < count; ++i) {
        const std::uint8_t flags = reader.u8();
        const double progress = reader.f64();
        if (!reader.ok()) return;
        // Rows past this build's table are a newer server's; the handshake
        // keeps that from happening, and they are skipped if it ever does.
        if (i >= kAchievementCount) continue;
        AchievementState& state = next[i];
        state.claimed = (flags & net::kAchievementClaimed) != 0;
        state.styleWorn = (flags & net::kAchievementStyleWorn) != 0;
        state.progress = std::isfinite(progress) && progress > 0 ? progress : 0.0;
    }
    if (!reader.ok()) return;
    achievements_ = std::move(next);
}

int NetClient::claimableAchievements() const {
    int count = 0;
    const std::size_t rows = std::min(achievements_.size(), static_cast<std::size_t>(kAchievementCount));
    for (std::size_t i = 0; i < rows; ++i) {
        if (!achievements_[i].claimed && achievements_[i].progress >= kAchievements[i].target) ++count;
    }
    return count;
}

void NetClient::requestAchievements() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RequestAchievements);
    send(w);
}

void NetClient::claimAchievement(int index) {
    if (index < 0 || index >= kAchievementCount) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ClaimAchievement);
    w.u16(static_cast<std::uint16_t>(index));
    send(w);
}

void NetClient::setNameStyle(int index) {
    if (index >= kAchievementCount) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetNameStyle);
    w.u16(index < 0 ? std::uint16_t{0xFFFF} : static_cast<std::uint16_t>(index));
    send(w);
}

void NetClient::handleNotifications(ByteReader& reader) {
    const bool more = reader.boolean();
    const std::uint16_t count = reader.u16();
    std::vector<NotificationEntry> page;
    page.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) {
        NotificationEntry entry;
        entry.id = reader.str();
        entry.kind = static_cast<net::NotificationKind>(reader.u8());
        entry.subject = reader.u16();
        entry.message = reader.str();
        entry.timestampMillis = reader.f64();
        page.push_back(std::move(entry));
    }
    if (!reader.ok()) return;

    // A page asked for from the newest end REPLACES the feed; one asked for
    // from behind the oldest entry held APPENDS to it. That is the browser's
    // rule, and it is what lets the panel keep scrolling into older pages
    // without the newest page arriving twice.
    if (notificationsPaging_) {
        notifications_.insert(notifications_.end(), page.begin(), page.end());
    } else {
        notifications_ = std::move(page);
    }
    notificationsMore_ = more;
    notificationsPending_ = false;
    ++notificationsRevision_;
}

void NetClient::handleSquadUpdate(ByteReader& reader) {
    SquadState next;
    next.inSquad = reader.boolean();
    if (next.inSquad) {
        next.id = reader.str();
        next.isPublic = reader.boolean();
        const std::uint8_t count = reader.u8();
        next.members.reserve(count);
        for (std::uint8_t i = 0; i < count; ++i) {
            SquadState::Member member;
            member.account = reader.str();
            member.name = reader.str();
            member.netId = reader.u32();
            const std::uint8_t flags = reader.u8();
            member.leader = (flags & 1u) != 0;
            member.bot = (flags & 2u) != 0;
            next.members.push_back(std::move(member));
        }
    }
    if (!reader.ok()) return;
    // In a squad, by whatever road: an invite still up is spent or moot.
    if (next.inSquad) squadInvite_ = SquadInvite{};
    squad_ = std::move(next);
}

void NetClient::handleSquadInviteReceived(ByteReader& reader) {
    SquadInvite invite;
    invite.fromUsername = reader.str();
    const std::uint32_t lifetimeMillis = reader.u32();
    if (!reader.ok()) return;
    invite.waiting = true;
    invite.expiresAtMillis = wallClockMillis() + static_cast<std::int64_t>(lifetimeMillis);
    squadInvite_ = std::move(invite);
}

void NetClient::handleGuildUpdate(ByteReader& reader) {
    GuildState next;
    next.joined = reader.boolean();
    if (next.joined) {
        next.tag = reader.str();
        next.name = reader.str();
        next.description = reader.str();
        next.leader = reader.str();
        const std::uint16_t count = reader.u16();
        next.members.reserve(count);
        for (std::uint16_t i = 0; i < count; ++i) {
            GuildState::Member member;
            member.name = reader.str();
            member.online = reader.boolean();
            member.location = reader.str();
            member.officer = reader.u8() != 0;
            next.members.push_back(std::move(member));
        }
    }
    if (!reader.ok()) return;
    guild_ = std::move(next);
    // Joining answers whatever invitation was outstanding, exactly as
    // applyGuildUpdate drops `pendingInvite` when it is handed a guild.
    if (guild_.joined) guildInvite_ = {};
}

void NetClient::handleGuildMapUpdate(ByteReader& reader) {
    const std::uint16_t count = reader.u16();
    std::vector<std::uint32_t> ids;
    ids.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) ids.push_back(reader.u32());
    if (!reader.ok()) return;
    guildmateIds_ = std::move(ids);
}

void NetClient::handleGuildInviteReceived(ByteReader& reader) {
    GuildInvite invite;
    invite.guildName = reader.str();
    invite.fromUsername = reader.str();
    invite.displayName = reader.str();
    if (!reader.ok()) return;
    invite.waiting = true;
    invite.justArrived = true;
    guildInvite_ = std::move(invite);
}

void NetClient::installLocalCollision(Realm realm) {
    // The wire has just installed this realm's COARSE grid, which is
    // authoritative and is what the minimap paints and what every shape test
    // fast-rejects against. What it cannot carry is the geometry: a cell blocks
    // with the shapes its tile was drawn with -- a triangle under a diagonal, an
    // L inside a hut -- and there are thousands of them. Those live in the map
    // file, which this client already stages for its art, and which the
    // handshake's content hash has proved identical to the server's copy --
    // the TILESET the map names included, since that is where the shapes
    // themselves live (ContentRegistry::foldMapsIntoHash).
    //
    // So the exact answer is rebuilt here, from the file, through the SAME
    // function the server loads with (Terrain::setCollisionShapes, by way of
    // loadCollisionShapes). There is one place that turns a map into collision
    // and this is not a second one.
    terrain_.clearCollisionShapes(realm);

    if (realm == kAdminArenaRealm) {
        // Not a staged file: built from the layout that came with the grid,
        // over the staged base map and tileset, by the server's own builder.
        *adminArenaMap_ = MapData{};
        ++adminArenaRevision_;
        if (worldMaps_ == nullptr) return;
        TiledMap built;
        std::string path, error;
        if (!buildAdminArenaMap(terrain_.adminArena, *worldMaps_, built, path, error) ||
            !terrain_.setCollisionShapes(built, realm)) {
            clientLog(LogLevel::Warning, "[map] could not build the admin arena (%s); drawing its grid",
                      error.empty() ? "its size does not match the grid" : error.c_str());
            return;
        }
        adminArenaMap_->setId(kAdminArenaMapId);
        adminArenaMap_->loadTiled(built, path, error, realm);
        return;
    }

    if (realm == kCustomRealm) {
        // The Custom mode's ground: no map entry and no grid, but the endless
        // generator, bounded, from the world this client's own WorldMaps made
        // off the same manifest the server's did.
        if (worldMaps_ != nullptr && worldMaps_->customWorld()) {
            terrain_.setEndlessWorld(realm, worldMaps_->customWorld(), kCustomReachTiles);
        }
        return;
    }

    const MapData* map = worldMaps_ != nullptr ? worldMaps_->forRealm(realm) : nullptr;
    const std::string path = map != nullptr ? map->sourcePath() : std::string();
    if (path.empty()) {
        // No local map for this realm: this client collides against whole
        // cells, straight off the wire's grid. That is the SAFE direction to be
        // wrong in -- a cell that blocks anywhere is treated as blocking
        // everywhere, so this client believes in more wall than there is, never
        // less. It loses a body-width of ground at a slope and it never draws a
        // flower standing inside something solid. The realms with no map file
        // at all (the arena, the maze) answer for their own geometry and never
        // come through here.
        return;
    }

    if (map->endless() != nullptr) {
        // An endless realm has no file and was sent no grid: its chunks are
        // baked here, as they are needed, by the same world the server bakes
        // them with -- the one this client's own WorldMaps made.
        terrain_.setEndlessWorld(realm, map->endlessWorld());
        return;
    }
    std::string error;
    if (!terrain_.loadCollisionShapes(path, error, realm)) {
        // Worth a line: it means this client is playing with coarser collision
        // than the server is enforcing, which is playable but visibly wrong at
        // every authored edge.
        clientLog(LogLevel::Warning,
                  "[map] %s: could not read the collision shapes (%s); this client falls back "
                  "to whole-cell collision",
                     path.c_str(), error.c_str());
    }
}

void NetClient::handleJoinAccepted(ByteReader& reader) {
    // Joining resets nothing on the server's session, but a reconnect makes a
    // new one that wants the board; forget what was sent so the next frame
    // restates the setting.
    mobDamageBoardPrefsSent_ = 3;
    exploringSent_ = -1;
    trial_ = TrialView{};
    reader.u32();   // the body's net id: the first snapshot names it (SpawnIsSelf)
    const Vec2 spawn = reader.position();
    reader.u32();   // tick, informational
    const std::int64_t mazeDay = reader.i64();
    // Answered, whether or not what follows is usable.
    joinPending_ = false;

    // The map the body was put in: which realm it is, how big it is, and its
    // coarse grid. All three travel together because the server is the one that
    // decides which world a body went into, and maps are not all one size. The
    // exact shapes inside those cells are not on the wire; they are rebuilt from
    // the local file below.
    Realm realm = Realm::Overworld;
    std::string mapError;
    if (!readMapGrid(reader, terrain_, realm, mapError)) {
        #if NDEBUG
        status_ = Status::Failed;
        lastError_ = "Server sent an invalid map: " + mapError;
        dialer_.disconnect();
        return;
        #endif
    }

    // The grid is in; give the realm its exact geometry from the local file.
    installLocalCollision(realm);

    status_ = Status::Playing;
    dead_ = false;
    revived = false;
    view_.clear();
    chatBubbles_.clear();
    // After the clear, which resets it: the realm is the one thing about the
    // new body the snapshot stream never restates. The maze is built from the
    // server's day number so the walls drawn are the walls collided with.
    view_.setRealm(realm);
    setActiveMazeDay(mazeDay);
    // Where the body is until the first snapshot says so: the App pins the
    // camera here rather than on the view's zeroed self. Not flagged as a
    // realm change -- the join's own snap (App::enterGame) covers the camera.
    realmArrival_ = spawn;
}

void NetClient::handleRealmChange(ByteReader& reader, bool preserveView) {
    const Vec2 arrival = reader.position();
    Realm realm = Realm::Overworld;
    std::string mapError;
    if (!readMapGrid(reader, terrain_, realm, mapError)) {
        // A malformed grid is not worth dropping the connection over the way a
        // join is: the flower is already in the world, and the next snapshot
        // will still draw it. Keeping the old map would draw the WRONG walls,
        // so the realm is left alone and the jump simply does not take here.
        clientLog(LogLevel::Error, "[net] realm change carried an invalid map: %s", mapError.c_str());
        return;
    }
    // A new realm is a new map: its shapes have to be built from ITS file, and
    // the realm left behind keeps the ones it already had, because a pad leads
    // back.
    installLocalCollision(realm);
    // The view holds entities in the realm it was streaming; every one of them
    // is in another coordinate space now and none of them will be restated.
    if(!preserveView || view_.realm()!=realm){view_.clear();chatBubbles_.clear();}
    view_.setRealm(realm);
    // The camera must not ease across two worlds. The App snaps it to the
    // arrival on the frame it sees the realm change, which is what this flag
    // is for -- the snapshot stream restates the body a moment later, and
    // between the two there would otherwise be nothing to look at.
    realmArrival_ = arrival;
    realmChanged_ = true;
}

void NetClient::handleRiftState(ByteReader& reader) {
    RiftView rift;
    rift.open = reader.u8() != 0;
    rift.realm = realmFromByte(reader.u8());
    rift.position = reader.position();
    rift.radius = reader.f32();
    if (reader.ok()) rift_ = rift;
}

void NetClient::handleWaveState(ByteReader& reader) {
    WaveView wave;
    wave.known = true;
    const std::uint8_t phase = reader.u8();
    const std::uint8_t biome = reader.u8();
    wave.wave = reader.u16();
    wave.timer = reader.f32();
    wave.redTimer = reader.f32();
    wave.radius = reader.f32();
    const std::uint16_t groups = reader.u16();
    if (!reader.ok() || phase > static_cast<std::uint8_t>(WavePhase::Playing) ||
        biome >= static_cast<std::uint8_t>(WaveBiome::Count)) {
        return;
    }
    wave.phase = static_cast<WavePhase>(phase);
    wave.biome = static_cast<WaveBiome>(biome);
    wave.groups.reserve(groups);
    for (std::uint16_t i = 0; i < groups; ++i) {
        WaveView::Group group;
        group.mobIndex = reader.u16();
        const std::uint8_t rarity = reader.u8();
        group.count = reader.u16();
        if (!reader.ok() || rarity >= kRarityCount || group.mobIndex >= content().mobCount()) return;
        group.rarity = static_cast<Rarity>(rarity);
        wave.groups.push_back(group);
    }
    // The client's own copy of the disc, which is what its collision and
    // placement questions about this realm are answered from.
    if (std::isfinite(wave.radius) && wave.radius > 0.0) {
        wave.radius = std::min<double>(wave.radius, kWavesMaxRadius);
        terrain_.wavesRadius = wave.radius;
    }
    wave_ = std::move(wave);
}

void NetClient::handleTrialProgress(ByteReader& reader) {
    TrialProgressView progress;
    progress.known = true;
    progress.season = reader.u32();
    progress.discovered = reader.u8() != 0;
    progress.unlockedFloor = reader.u8();
    const std::uint8_t buff = reader.u8();
    if (buff >= static_cast<std::uint8_t>(TrialBuffKind::Count)) return;
    progress.buff = static_cast<TrialBuffKind>(buff);
    for (int i = 0; i < kTrialFloorCount; ++i) {
        progress.cleared[i] = reader.u8() != 0;
        progress.bestStars[i] = std::min<int>(reader.u8(), 9);
        progress.claimable[i] = reader.u8() != 0;
    }
    progress.parkedFloor = reader.u8();
    progress.parkedChamber = reader.u8();
    if (progress.parkedFloor > kTrialFloorCount) progress.parkedFloor = 0;
    if (!reader.ok()) return;
    if (trialProgress_.known && trialProgress_.season != progress.season &&
        trialIsRefreshing(trialReward_.floor)) {
        trialReward_ = TrialRewardReceipt{};
    }
    trialProgress_ = progress;
}

void NetClient::handleTrialRewardClaimed(ByteReader& reader) {
    TrialRewardReceipt receipt;
    receipt.known = true;
    receipt.ok = reader.u8() != 0;
    receipt.floor = reader.u8();
    receipt.stars = reader.u32();
    receipt.xp = reader.f64();
    receipt.petal = reader.str();
    receipt.petals = reader.u32();
    receipt.fullBonus = reader.u8() != 0;
    receipt.reason = reader.str();
    if (reader.ok()) trialReward_ = std::move(receipt);
}

void NetClient::handleTrialState(ByteReader& reader) {
    TrialView trial;
    trial.known = true;
    const std::uint8_t phase = reader.u8();
    trial.floor = reader.u8();
    trial.chamber = reader.u8();
    const std::uint8_t challenge = reader.u8();
    trial.stars = reader.u8();
    trial.deaths = reader.u8();
    const std::uint8_t biome = reader.u8();
    const std::uint8_t buff = reader.u8();
    trial.elapsed = reader.f32();
    trial.threeStar = reader.f32();
    trial.failure = reader.f32();
    trial.reviveRemaining = reader.f32();
    trial.radius = reader.f32();
    trial.killed = reader.u8();
    trial.total = reader.u8();
    trial.chamberStars = reader.u8();
    if (!reader.ok() || phase > static_cast<std::uint8_t>(TrialPhase::Failed) ||
        challenge > static_cast<std::uint8_t>(TrialChallenge::Timed) ||
        biome >= static_cast<std::uint8_t>(WaveBiome::Count) ||
        buff >= static_cast<std::uint8_t>(TrialBuffKind::Count) || trial.floor < 1 ||
        trial.floor > kTrialFloorCount || trial.chamber < 1 ||
        trial.chamber > kTrialChambersPerFloor || trial.chamberStars > 3 ||
        !std::isfinite(trial.radius) ||
        trial.radius <= 0.0) {
        return;
    }
    trial.phase = static_cast<TrialPhase>(phase);
    trial.challenge = static_cast<TrialChallenge>(challenge);
    trial.biome = static_cast<WaveBiome>(biome);
    trial.buff = static_cast<TrialBuffKind>(buff);
    const int slot = trialRealmIndex(view_.realm());
    if (slot >= 0) terrain_.trialRadii[static_cast<std::size_t>(slot)] = trial.radius;
    trial_ = trial;
}

void NetClient::handleMazeInfo(ByteReader& reader) {
    const std::int64_t day = reader.i64();
    if (!reader.ok()) return;
    setActiveMazeDay(day);
}

void NetClient::pushChat(net::ChatChannel channel, std::string author, std::string text,
                         std::uint32_t speakerNetId, std::uint64_t messageId) {
    ChatLine line;
    line.channel = channel;
    line.author = std::move(author);
    line.text = std::move(text);
    line.speakerNetId = speakerNetId;
    line.messageId = messageId;
    line.wallClockMillis = wallClockMillis();

    // Only what somebody in the world said floats over the world: a System
    // announcement or a squad's private line has no body to sit over.
    //
    // Flattened through the same parser the transcript styles itself with, so
    // the bubble says what the transcript says. A bubble is one pill of one
    // colour, so the styling is dropped rather than honoured -- but a line
    // whose tags were left in it would show them as literal angle brackets.
    if (channel == net::ChatChannel::Global || channel == net::ChatChannel::Local) {
        std::string spoken = markupPlainText(line.text);
        // A bubble is one pill on one row; a hard break inside it would
        // otherwise draw as a missing glyph in the middle of the line.
        std::replace(spoken.begin(), spoken.end(), '\n', ' ');
        chatBubbles_.add(speakerNetId, std::move(spoken), messageId);
    }

    // Both copies of a whisper name the other party, so whichever way the
    // last one went, its author is who a reply goes to.
    if ((channel == net::ChatChannel::Whisper || channel == net::ChatChannel::WhisperSent) &&
        !line.author.empty()) {
        whisperPartner_ = line.author;
    }

    chat_.push_back(std::move(line));
    ++chatSeq_;
    trimChat();
}

void NetClient::addSystemMessage(const std::string& text) {
    pushChat(net::ChatChannel::System, "System", text);
}

void NetClient::addLocalChat(const std::string& author, const std::string& text,
                             net::ChatChannel channel) {
    pushChat(channel, author, text);
}

const CustomSkin* NetClient::findSkin(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const CustomSkin& skin : skinCatalog_) {
        if (skin.id == id) return &skin;
    }
    return nullptr;
}

SkinVote NetClient::skinVote(const std::string& id) const {
    const auto found = skinVotes_.find(id);
    return found == skinVotes_.end() ? SkinVote::None : found->second;
}

bool NetClient::isFavoriteSkin(const std::string& id) const {
    return favoriteSkins_.count(id) != 0;
}

void NetClient::handleSkinCatalog(ByteReader& reader) {
    const std::uint8_t standing = reader.u8();
    const std::string equipped = reader.str();
    const std::uint16_t count = reader.u16();
    std::vector<CustomSkin> skins;
    skins.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) {
        CustomSkin skin;
        if (!readCustomSkin(reader, skin)) break;
        skins.push_back(std::move(skin));
    }
    std::unordered_map<std::string, SkinVote> votes;
    const std::uint16_t voteCount = reader.u16();
    for (std::uint16_t i = 0; i < voteCount && reader.ok(); ++i) {
        std::string id = reader.str();
        const std::uint8_t vote = reader.u8();
        if (vote == static_cast<std::uint8_t>(SkinVote::Like) ||
            vote == static_cast<std::uint8_t>(SkinVote::Dislike)) {
            votes[std::move(id)] = static_cast<SkinVote>(vote);
        }
    }
    std::unordered_set<std::string> favorites;
    const std::uint16_t favoriteCount = reader.u16();
    for (std::uint16_t i = 0; i < favoriteCount && reader.ok(); ++i) favorites.insert(reader.str());
    if (!reader.ok()) return;
    // Added to, not replaced: it is only the worn skin, and it comes again
    // whenever the standing changes, which must not cost the skins this
    // client has already been sent.
    rememberSkins(std::move(skins));
    skinAdmin_ = (standing & net::StandingAdmin) != 0;
    chatModerator_ = (standing & net::StandingChatModerator) != 0;
    equippedSkinId_ = equipped;
    skinVotes_ = std::move(votes);
    favoriteSkins_ = std::move(favorites);
}

namespace {

/// How long a page or a fetch is waited for before it is asked again: one the
/// server refused, or never answered.
constexpr double kSkinRetryMillis = 5000.0;

/// Reads `count` skins, stopping at the first that does not decode.
std::vector<CustomSkin> readSkins(ByteReader& reader, std::uint16_t count) {
    std::vector<CustomSkin> skins;
    skins.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) {
        CustomSkin skin;
        if (!readCustomSkin(reader, skin)) break;
        skins.push_back(std::move(skin));
    }
    return skins;
}

/// Removes skin `id` from `skins`; whether it was there.
bool eraseSkin(std::vector<CustomSkin>& skins, const std::string& id) {
    const auto gone = std::remove_if(skins.begin(), skins.end(),
                                     [&](const CustomSkin& s) { return s.id == id; });
    const bool found = gone != skins.end();
    skins.erase(gone, skins.end());
    return found;
}

} // namespace

void NetClient::forgetSkinRequests() {
    skinBrowse_ = SkinBrowse{};
    browseStarted_ = false;
    browseRetryAtMillis_ = 0;
    skinAskedAt_.clear();
}

void NetClient::rememberSkins(std::vector<CustomSkin> skins) {
    if (skins.empty()) return;
    std::unordered_map<std::string, std::size_t> at;
    at.reserve(skinCatalog_.size());
    for (std::size_t i = 0; i < skinCatalog_.size(); ++i) at.emplace(skinCatalog_[i].id, i);
    for (CustomSkin& skin : skins) {
        skinAskedAt_.erase(skin.id);
        const auto known = at.find(skin.id);
        if (known != at.end()) {
            skinCatalog_[known->second] = std::move(skin);
        } else {
            at.emplace(skin.id, skinCatalog_.size());
            skinCatalog_.push_back(std::move(skin));
        }
    }
}

void NetClient::browseSkins(SkinSort sort, const std::string& search, bool more, SkinKind kind) {
    if (!haveSession()) return;
    const std::string needle = skinSearchNeedle(search);
    if (!browseStarted_ || kind != skinBrowse_.kind || sort != skinBrowse_.sort ||
        needle != skinBrowse_.needle) {
        skinBrowse_ = SkinBrowse{};
        skinBrowse_.kind = kind;
        skinBrowse_.sort = sort;
        skinBrowse_.needle = needle;
        browseStarted_ = true;
        browseRetryAtMillis_ = 0;
        // Whatever the old listing still had in flight is dropped on arrival.
        ++browseToken_;
    }
    const double now = renderClockMillis();
    if (skinBrowse_.pending && now - browseSentAtMillis_ < kSkinRetryMillis) return;
    if (now < browseRetryAtMillis_) return;
    if (skinBrowse_.loaded && (!more || skinBrowse_.skins.size() >= skinBrowse_.total)) return;
    skinBrowse_.pending = true;
    browseSentAtMillis_ = now;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::BrowseSkins);
    w.u32(browseToken_);
    w.u8(static_cast<std::uint8_t>(sort));
    w.str(needle);
    w.u32(static_cast<std::uint32_t>(skinBrowse_.skins.size()));
    w.u8(static_cast<std::uint8_t>(kind));
    send(w);
}

void NetClient::handleSkinPage(ByteReader& reader) {
    const std::uint32_t token = reader.u32();
    const bool refused = reader.boolean();
    if (!reader.ok() || !browseStarted_ || token != browseToken_) return;
    skinBrowse_.pending = false;
    if (refused) {
        browseRetryAtMillis_ = renderClockMillis() + kSkinRetryMillis;
        return;
    }
    const std::uint32_t total = reader.u32();
    reader.u32();   // offset: where the page started in the server's list
    const std::uint16_t count = reader.u16();
    std::vector<CustomSkin> skins = readSkins(reader, count);
    if (!reader.ok()) {
        browseRetryAtMillis_ = renderClockMillis() + kSkinRetryMillis;
        return;
    }
    skinBrowse_.loaded = true;
    skinBrowse_.total = total;
    // Appended where it lands, skipping any skin already listed: a vote or a
    // publish between two pages can move one skin across the boundary.
    std::unordered_set<std::string> listed;
    for (const CustomSkin& skin : skinBrowse_.skins) listed.insert(skin.id);
    for (const CustomSkin& skin : skins) {
        if (listed.insert(skin.id).second) skinBrowse_.skins.push_back(skin);
    }
    // An empty page is the end, whatever the count said: asking again for it
    // would only bring back another.
    if (skins.empty()) skinBrowse_.total = static_cast<std::uint32_t>(skinBrowse_.skins.size());
    rememberSkins(std::move(skins));
}

void NetClient::handleSkinsFetched(ByteReader& reader) {
    const std::uint16_t count = reader.u16();
    std::vector<CustomSkin> skins = readSkins(reader, count);
    const std::uint16_t missing = reader.u16();
    std::vector<std::string> gone;
    for (std::uint16_t i = 0; i < missing && reader.ok(); ++i) gone.push_back(reader.str());
    if (!reader.ok()) return;
    rememberSkins(std::move(skins));
    for (const std::string& id : gone) {
        skinAskedAt_[id] = std::numeric_limits<double>::infinity();
    }
}

void NetClient::requestMissingSkins() {
    if (!haveSession()) return;
    const double now = renderClockMillis();
    std::vector<std::string> wanted;
    for (const auto& entry : view_.entities()) {
        const std::string& id = entry.second.equippedSkinId;
        if (id.empty() || findSkin(id) != nullptr || !skinFetchDue(id, now)) continue;
        if (std::find(wanted.begin(), wanted.end(), id) != wanted.end()) continue;
        wanted.push_back(id);
        if (static_cast<int>(wanted.size()) == kMaxSkinFetch) break;
    }
    if (!wanted.empty()) sendSkinFetch(wanted, now);
}

bool NetClient::skinFetchDue(const std::string& id, double now) const {
    const auto asked = skinAskedAt_.find(id);
    // Infinity, for a skin that is gone, never comes round again.
    return asked == skinAskedAt_.end() || now - asked->second >= kSkinRetryMillis;
}

void NetClient::sendSkinFetch(const std::vector<std::string>& ids, double now) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::FetchSkins);
    w.u8(static_cast<std::uint8_t>(ids.size()));
    for (const std::string& id : ids) {
        w.str(id);
        skinAskedAt_[id] = now;
    }
    send(w);
}

NetClient::SkinPresence NetClient::requireSkin(const std::string& id) {
    if (id.empty()) return SkinPresence::Gone;
    if (findSkin(id) != nullptr) return SkinPresence::Held;
    const auto asked = skinAskedAt_.find(id);
    if (asked != skinAskedAt_.end() && std::isinf(asked->second)) return SkinPresence::Gone;
    const double now = renderClockMillis();
    if (haveSession() && skinFetchDue(id, now)) sendSkinFetch({id}, now);
    return SkinPresence::Unknown;
}

void NetClient::handleSkinPublished(ByteReader& reader) {
    CustomSkin skin;
    if (!readCustomSkin(reader, skin)) return;
    // In the Browse list, an edit replaces its card. A new skin goes on top
    // of a Newest listing whose search would show it: the server counts it
    // in from now on, so the next page's offset counts it too. Anywhere else
    // it waits for the listing to be asked for again.
    bool listed = false;
    for (CustomSkin& known : skinBrowse_.skins) {
        if (known.id != skin.id) continue;
        known = skin;
        listed = true;
        break;
    }
    if (!listed && skin.editedAt == 0 && skinBrowse_.loaded &&
        skinBrowse_.kind == skin.kind && skinBrowse_.sort == SkinSort::Newest &&
        skinMatchesSearch(skin.name, skin.author, skinBrowse_.needle)) {
        skinBrowse_.skins.insert(skinBrowse_.skins.begin(), skin);
        ++skinBrowse_.total;
    }
    // Replaced in place when it is already known: a republished id is an
    // edit, and appending it would leave two copies.
    std::vector<CustomSkin> one;
    one.push_back(std::move(skin));
    rememberSkins(std::move(one));
}

void NetClient::handleCreationDesigns(ByteReader& reader) {
    const std::uint16_t count = reader.u16();
    for (std::uint16_t i = 0; i < count && reader.ok(); ++i) {
        const std::uint8_t kind = reader.u8();
        const std::uint16_t index = reader.u16();
        const std::uint8_t flags = reader.u8();
        if (!reader.ok()) return;
        // A kind this build does not know cannot be skipped: its record's
        // length is unknown. Nothing after it is read.
        if (kind != net::kCreationDesignPetal && kind != net::kCreationDesignMob) return;
        const bool petal = kind == net::kCreationDesignPetal;
        const bool retired = (flags & net::kCreationDesignRetired) != 0;
        if ((flags & net::kCreationDesignHasSkin) != 0) {
            CustomSkin skin;
            // A record that will not decode leaves the reader out of step:
            // nothing after it can be trusted either.
            if (!readCustomSkin(reader, skin)) return;
            std::string error;
            // The very entry the server built it from, so both ends hold the
            // same type at the same index.
            const Json entry = creationEntry(petal ? SkinKind::Petal : SkinKind::Mob, skin.name,
                                             skin.shapes, skin.stats);
            std::uint16_t put = kInvalidIndex;
            if (petal) {
                put = mutableContent().putCreationPetal(index, skin.id, entry, retired, error,
                                                        /*relocate=*/true);
            } else {
                put = mutableContent().putCreationMob(index, skin.id, entry, retired,
                                                      skin.stats.drops, error, /*relocate=*/true);
            }
            if (put == kInvalidIndex) {
                clientLog(LogLevel::Warning, "[custom] %s design %s at %u: %s",
                          petal ? "petal" : "mob", skin.id.c_str(), static_cast<unsigned>(index),
                          error.c_str());
                // Still a type at that index, so the ones above stay in step.
                if (petal) mutableContent().retireCreationPetal(index, true);
                else mutableContent().retireCreationMob(index, true);
            }
        } else if (petal) {
            mutableContent().retireCreationPetal(index, retired);
        } else {
            mutableContent().retireCreationMob(index, retired);
        }
        creationDesignsChanged_.push_back({petal, index});
    }
}

void NetClient::handleSkinDeleted(ByteReader& reader) {
    const std::string id = reader.str();
    if (!reader.ok() || id.empty()) return;
    eraseSkin(skinCatalog_, id);
    if (eraseSkin(skinBrowse_.skins, id) && skinBrowse_.total > 0) --skinBrowse_.total;
    skinAskedAt_.erase(id);
    if (equippedSkinId_ == id) equippedSkinId_.clear();
    skinVotes_.erase(id);
    favoriteSkins_.erase(id);
}

void NetClient::handleSkinVotes(ByteReader& reader) {
    const std::string id = reader.str();
    const std::uint32_t likes = reader.u32();
    const std::uint32_t dislikes = reader.u32();
    if (!reader.ok()) return;
    // The card keeps its place in a Top rated listing: reordering under the
    // pointer would move what the player is about to click.
    for (std::vector<CustomSkin>* list : {&skinCatalog_, &skinBrowse_.skins}) {
        for (CustomSkin& skin : *list) {
            if (skin.id != id) continue;
            skin.likes = likes;
            skin.dislikes = dislikes;
            break;
        }
    }
}

void NetClient::handleSkinOpinion(ByteReader& reader) {
    const std::string id = reader.str();
    const std::uint8_t vote = reader.u8();
    const bool favorite = reader.boolean();
    if (!reader.ok() || id.empty()) return;
    if (vote == static_cast<std::uint8_t>(SkinVote::Like) ||
        vote == static_cast<std::uint8_t>(SkinVote::Dislike)) {
        skinVotes_[id] = static_cast<SkinVote>(vote);
    } else {
        skinVotes_.erase(id);
    }
    if (favorite) favoriteSkins_.insert(id);
    else favoriteSkins_.erase(id);
    // Unstarred, it leaves the Favorites listing, and the server's: the next
    // page's offset must not count it.
    if (!favorite && skinBrowse_.sort == SkinSort::Favorites &&
        eraseSkin(skinBrowse_.skins, id) && skinBrowse_.total > 0) {
        --skinBrowse_.total;
    }
}

void NetClient::handleChat(ByteReader& reader) {
    const auto channel = static_cast<net::ChatChannel>(reader.u8());
    std::string author = reader.str();
    std::string text = reader.str();
    const std::uint32_t speakerNetId = reader.u32();
    const std::uint64_t messageId = reader.u64();
    if (!reader.ok()) return;
    pushChat(channel, std::move(author), std::move(text), speakerNetId, messageId);
    // Live lines only: a backlog replays what was said before this client
    // was here (handleChatHistory), and a banner for it would be news a
    // minute old.
    if (channel == net::ChatChannel::Admin) {
        adminAnnouncement_.author = chat_.back().author;
        adminAnnouncement_.text = markupPlainText(chat_.back().text);
        ++adminAnnouncement_.sequence;
    }
}

void NetClient::handleChatDeleted(ByteReader& reader) {
    const std::uint64_t id = reader.u64();
    if (!reader.ok() || id == 0) return;
    chatBubbles_.remove(id);
    chat_.erase(std::remove_if(chat_.begin(), chat_.end(),
                               [id](const ChatLine& line) { return line.messageId == id; }),
                chat_.end());
}

void NetClient::handleChatHistory(ByteReader& reader) {
    const std::uint8_t count = reader.u8();
    std::vector<ChatLine> backlog;
    backlog.reserve(count);
    for (std::uint8_t i = 0; i < count; ++i) {
        ChatLine line;
        line.channel = static_cast<net::ChatChannel>(reader.u8());
        line.author = reader.str();
        line.text = reader.str();
        // Stamped with when it was SAID. No bubble and no speaker: whoever
        // said it may have left, and a net id from then may be somebody else
        // now.
        line.wallClockMillis = static_cast<std::int64_t>(reader.f64());
        line.messageId = reader.u64();
        backlog.push_back(std::move(line));
    }
    if (!reader.ok()) return;
    if (chatBackfilled_) return;
    chatBackfilled_ = true;

    // At the top, so chatSeq_ is left alone: it counts lines landing at the
    // BOTTOM, which is what a reader scrolled back through the box is held
    // still against, and nothing landed there.
    chat_.insert(chat_.begin(), std::make_move_iterator(backlog.begin()),
                 std::make_move_iterator(backlog.end()));
    trimChat();
}

void NetClient::trimChat() {
    if (chat_.size() <= kMaxChatLines) return;
    // Newest first, counting each kind: a line is kept while its kind is
    // under its cap. Only old lines go, so chatSeq_ -- which counts lines
    // landing at the bottom -- means what it did.
    std::size_t supers = 0, others = 0;
    std::vector<bool> keep(chat_.size(), false);
    for (std::size_t i = chat_.size(); i-- > 0;) {
        std::size_t& count = isSuperBossLine(chat_[i]) ? supers : others;
        if (count < kMaxChatLines) {
            ++count;
            keep[i] = true;
        }
    }
    std::size_t out = 0;
    for (std::size_t i = 0; i < chat_.size(); ++i) {
        if (!keep[i]) continue;
        if (out != i) chat_[out] = std::move(chat_[i]);
        ++out;
    }
    chat_.resize(out);
}

void NetClient::handleNotice(ByteReader& reader) {
    // The reference has no toast layer: a server notice is a System line in
    // the transcript and nothing else, whatever its severity. The one banner
    // this client raises is for the Admin channel (handleChat), not for these.
    const auto severity = static_cast<net::NoticeSeverity>(reader.u8());
    std::string text = reader.str();
    if (!reader.ok()) return;
    // The one thing the severity does decide: a Bad notice while a join is
    // waiting is that join refused -- it is the only answer other than
    // JoinAccepted the server gives one (GameServer::handleJoin) -- and the
    // loading screen has to come down to the lobby, where this line is shown.
    if (severity == net::NoticeSeverity::Bad) joinPending_ = false;
    if (boost_view::take(text)) return;   // the boost readout, not a chat line
    if (afk_view::take(text)) return;     // the AFK check's prompt
    addSystemMessage(text);
}

void NetClient::handleDied(ByteReader& reader) {
    killerName_ = reader.str();
    reader.u32();   // xp lost
    reader.u32();   // ticks survived
    if (!reader.ok()) return;
    dead_ = true;
}

void NetClient::handleRevived(ByteReader& reader) {
    std::string reviverName = reader.str();
    if (!reader.ok()) return;
    dead_ = false;
    killerName_.clear();
    revived = true;
    // Composed here for the same reason the death card composes its own line:
    // the server sends the fact and the name, the client says it. An empty
    // name is a reviver whose body went away in the same tick, which still
    // deserves a line -- the player is standing and wants to know why.
    addSystemMessage(reviverName.empty() ? std::string("You were revived.")
                                         : "You were revived by " + reviverName + ".");
}

void NetClient::handlePong(ByteReader& reader, double arrivedMillis) {
    const std::uint64_t sentAt = reader.u64();
    reader.u64();   // server time
    if (!reader.ok()) return;

    // The answer to the last ping is timed from when that one left exactly;
    // any older one, from the whole millisecond it carried.
    const double sentMillis = sentAt == static_cast<std::uint64_t>(pingSentMillis_)
                                  ? pingSentMillis_
                                  : static_cast<double>(sentAt);
    pingHistory_.push_back(std::max(0.0, arrivedMillis - sentMillis));
    if (pingHistory_.size() > kPingSamples) pingHistory_.erase(pingHistory_.begin());
    double total = 0;
    for (const double sample : pingHistory_) total += sample;
    averagePingMillis_ = total / static_cast<double>(pingHistory_.size());
}

void NetClient::beginServerSession() {
    ++serverEpoch_;
    // The last host's round trips say nothing about this one's: a shard on
    // another machine can be 20 ms or 200 ms away. "--" until the first Pong,
    // as at sign-in, rather than ten stale samples averaged in.
    pingHistory_.clear();
    averagePingMillis_ = 0;
    serverDebugStatsFresh_ = false;
}

const char* NetClient::connectionQuality() const {
    if (averagePingMillis_ > 200.0) return "slow";
    if (averagePingMillis_ > 100.0) return "medium";
    return "good";
}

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

bool NetClient::takeServerDebugStats(ServerDebugStats& out) {
    if (!serverDebugStatsFresh_) return false;
    serverDebugStatsFresh_ = false;
    out = serverDebugStats_;
    return true;
}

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
              [](const WireEvent& a, const WireEvent& b) { return a.bytes > b.bytes; });
    if (top.size() > topCount) top.resize(topCount);
}

void NetClient::handleKick(ByteReader& reader) {
    const std::string reason = reader.str();
    if (!reader.ok()) return;
    lastError_ = reason;
    status_ = Status::Failed;
    dialer_.disconnect();
}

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

void NetClient::handleLeftWorld() {
    // The body is already gone on the server; this end forgets it the way a
    // LeaveGame of its own would, without sending one.
    if (status_ != Status::Playing) return;
    forgetWorld();
    leftWorld = true;
}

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
    if (petalRarity >= kRarityCount) next.petalId.clear();
    else next.petalRarity = static_cast<Rarity>(petalRarity);
    next.known = true;
    dailyStreak_ = next;
}

} // namespace flix

namespace flix { void NetClient::requestAdminTools(const Json& q) { ByteWriter w; beginMessage(w,net::ClientMessage::AdminTools); w.str(q.dump()); send(w); } }

namespace flix { double NetClient::pollRemainingSeconds() const { return std::max(0.0,(pollDeadlineMillis_-renderClockMillis())/1000.0); } }
