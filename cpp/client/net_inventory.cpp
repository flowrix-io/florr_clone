// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/net_client.h"

#include <algorithm>
#include <utility>

#include "shared/game/absorb.h"
#include "shared/game/achievements.h"

namespace flix {

// Set the loadout slot.
// Time O(bytes + frames), space O(bytes).
void NetClient::setLoadoutSlot(int slot, std::uint16_t petalIndex, Rarity rarity) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetLoadout);
    w.u8(static_cast<std::uint8_t>(slot));
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    send(w);
}

// Swap the loadout slots.
// Time O(bytes + frames), space O(bytes).
void NetClient::swapLoadoutSlots(int a, int b) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SwapLoadout);
    w.u8(static_cast<std::uint8_t>(a));
    w.u8(static_cast<std::uint8_t>(b));
    send(w);
}

// Swap the loadout rows.
// Time O(bytes + frames), space O(bytes).
void NetClient::swapLoadoutRows() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SwapLoadoutRows);
    send(w);
}

// Time O(bytes + frames), space O(bytes).
void NetClient::setPetalSpinFraction(double fraction) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetPetalSpin);
    w.f32(static_cast<float>(fraction));
    send(w);
}

// Save the loadout preset.
// Time O(bytes + frames), space O(bytes).
void NetClient::saveLoadoutPreset(int preset) {
    if (preset < 0 || preset >= kLoadoutPresetCount) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SaveLoadoutPreset);
    w.u8(static_cast<std::uint8_t>(preset));
    send(w);
}

// Load the loadout preset.
// Time O(bytes + frames), space O(bytes).
void NetClient::loadLoadoutPreset(int preset, bool autoSave) {
    if (preset < 0 || preset >= kLoadoutPresetCount) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::LoadLoadoutPreset);
    w.u8(static_cast<std::uint8_t>(preset));
    w.u8(autoSave ? net::kLoadPresetAutoSave : 0u);
    send(w);
}

// Use the petal.
// Time O(bytes + frames), space O(bytes).
void NetClient::usePetal(int slot) {
    if (slot < 0 || slot >= kLoadoutActiveSlots) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::UsePetal);
    w.u8(static_cast<std::uint8_t>(slot));
    send(w);
}

// Request a crafting attempt.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestCraft(std::uint16_t petalIndex, Rarity rarity, int count) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Craft);
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    w.u32(static_cast<std::uint32_t>(std::max(0, count)));
    send(w);
}

// Request an oracle crafting attempt.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestOracleCraft(std::uint16_t petalIndex, Rarity rarity) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::OracleCraft);
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    send(w);
}

// Get the oracle cooldown remaining time in milliseconds.
// Time O(1), space O(1).
double NetClient::oracleCooldownRemainingMillis() const {
    return std::max(0.0, oracleReadyAtMillis_ - renderClockMillis());
}

// Request a trade.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestTrade(std::uint16_t petalIndex, Rarity rarity) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Trade);
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    send(w);
}

// Get the trader cooldown remaining time in milliseconds.
// Time O(1), space O(1).
double NetClient::traderCooldownRemainingMillis() const {
    return std::max(0.0, traderReadyAtMillis_ - renderClockMillis());
}

// Request petal assembly.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestAssemble(Rarity rarity, std::uint8_t recipe, std::uint16_t count) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Assemble);
    w.u8(static_cast<std::uint8_t>(rarity));
    w.u8(recipe);
    w.u16(count);
    send(w);
}

// Request petal absorption.
// Time O(stacks + bytes + frames), space O(bytes).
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

// Request a Titan forge attempt.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestTitanForge(std::uint16_t petalIndex) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::TitanForge);
    w.u16(petalIndex);
    send(w);
}

// Request the Titan holder.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestTitanHolder(std::uint16_t petalIndex) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::TitanHolder);
    w.u16(petalIndex);
    send(w);
}

// Get the titan holder.
// Time O(1), space O(1) (expected).
const std::string* NetClient::titanHolder(std::uint16_t petalIndex) const {
    const auto found = titanHolders_.find(petalIndex);
    return found == titanHolders_.end() ? nullptr : &found->second.name;
}

// Get the titan forge wait.
// Time O(1), space O(1) (expected).
double NetClient::titanForgeWait(std::uint16_t petalIndex) const {
    const auto found = titanHolders_.find(petalIndex);
    if (found == titanHolders_.end()) return 0.0;
    return std::max(0.0, found->second.readyAtMillis - static_cast<double>(wallClockMillis()));
}

// Request a skill upgrade.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestUpgradeSkill(SkillId skill, int tier) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::UpgradeSkill);
    w.u8(static_cast<std::uint8_t>(skill));
    w.u8(static_cast<std::uint8_t>(tier));
    send(w);
}

void NetClient::requestRefundSkill(SkillId skill, int tier) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RefundSkill);
    w.u8(static_cast<std::uint8_t>(skill));
    w.u8(static_cast<std::uint8_t>(tier));
    send(w);
}

// Request a skill reset.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestResetSkills() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ResetSkills);
    send(w);
}

// Request a petal purchase.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestBuyPetal(std::uint16_t petalIndex, Rarity rarity, int offerSlot) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::BuyPetal);
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    w.u8(offerSlot >= 0 && offerSlot < net::kNoShopOffer ? static_cast<std::uint8_t>(offerSlot)
                                                         : net::kNoShopOffer);
    send(w);
}

// Request a kill coin roll.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestRollKillCoins() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RollKillCoins);
    send(w);
}

// Request code redemption.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestRedeemCode(const std::string& code) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RedeemCode);
    w.str(code);
    send(w);
}

// Handle the craft result message.
// Time O(bytes), space O(bytes).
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

// Handle the oracle result message.
// Time O(bytes), space O(bytes).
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

// Handle the trade result message.
// Time O(bytes), space O(bytes).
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

// Handle the titan forge result message.
// Time O(bytes), space O(bytes).
void NetClient::handleTitanForgeResult(ByteReader& reader) {
    TitanForgeOutcome outcome;
    outcome.success = reader.boolean();
    outcome.petalIndex = reader.u16();
    outcome.reason = reader.str();
    if (!reader.ok()) return;
    outcome.pending = true;
    titanForgeOutcome_ = std::move(outcome);
}

// Handle the assemble result message.
// Time O(bytes), space O(bytes).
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

// Handle the absorb result message.
// Time O(bytes), space O(bytes).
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

// Handle the request for the Titan holder.
// Time O(bytes), space O(bytes) (expected).
void NetClient::handleTitanHolder(ByteReader& reader) {
    const std::uint16_t petalIndex = reader.u16();
    std::string holder = reader.str();
    const double waitMillis = reader.u32() * 1000.0;
    if (!reader.ok()) return;
    titanHolders_[petalIndex] = {std::move(holder),
                                 static_cast<double>(wallClockMillis()) + waitMillis};
}

// Handle the shop result message.
// Time O(bytes), space O(bytes).
void NetClient::handleShopResult(ByteReader& reader) {
    const auto kind = static_cast<net::ShopResultKind>(reader.u8());
    const bool ok = reader.boolean();
    const double stars = reader.f64();
    std::string message = reader.str();
    const auto petal = reader.u16();
    const auto rarity = clampRarity(reader.u8());
    if (!reader.ok()) return;
    // The two panels share a wire format, but each consumes its own replies.
    if (kind == net::ShopResultKind::KillCoinRoll) {
        killCoinOutcome_ = {true, ok, std::move(message), petal, rarity};
    } else {
        shopOutcome_ = {true, kind == net::ShopResultKind::Redeem, ok, stars, std::move(message)};
    }
}

// Handle the request for the list of achievements.
// Time O(items), space O(1).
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

// Get the claimable achievements.
// Time O(rows), space O(1).
int NetClient::claimableAchievements() const {
    int count = 0;
    const std::size_t rows =
        std::min(achievements_.size(), static_cast<std::size_t>(kAchievementCount));
    for (std::size_t i = 0; i < rows; ++i) {
        if (!achievements_[i].claimed && achievements_[i].progress >= kAchievements[i].target) ++count;
    }
    return count;
}

// Request the list of achievements.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestAchievements() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::RequestAchievements);
    send(w);
}

// Claim the achievement.
// Time O(bytes + frames), space O(bytes).
void NetClient::claimAchievement(int index) {
    if (index < 0 || index >= kAchievementCount) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::ClaimAchievement);
    w.u16(static_cast<std::uint16_t>(index));
    send(w);
}

// Set the name style.
// Time O(bytes + frames), space O(bytes).
void NetClient::setNameStyle(int index) {
    if (index >= kAchievementCount) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::SetNameStyle);
    w.u16(index < 0 ? std::uint16_t{0xFFFF} : static_cast<std::uint16_t>(index));
    send(w);
}

} // namespace flix
