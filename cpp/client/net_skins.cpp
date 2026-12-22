// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/net_client.h"
#include "client/console_log.h"

#include <algorithm>
#include <utility>

#include "shared/game/creation.h"
#include "shared/core/text.h"

namespace flix {

// Publish the skin.
// Time O(bytes + T), space O(bytes + S).
void NetClient::publishSkin(const std::string& name, const std::vector<SkinShape>& shapes,
                            SkinKind kind, const CreationStats& stats) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::PublishSkin);
    w.str(name);
    const std::size_t count = std::min(shapes.size(), static_cast<std::size_t>(kMaxSkinShapes));
    w.u16(static_cast<std::uint16_t>(count)); // u16: kMaxSkinShapes is past a byte
    for (std::size_t i = 0; i < count; ++i)
        writeSkinShape(w, shapes[i]);
    w.u8(static_cast<std::uint8_t>(kind));
    if (kind != SkinKind::Skin) writeCreationStats(w, stats);
    send(w);
}

// Edit the skin.
// Time O(bytes + T), space O(bytes + S).
void NetClient::editSkin(const std::string& id, const std::string& name,
                         const std::vector<SkinShape>& shapes, const CreationStats& stats) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::EditSkin);
    w.str(id);
    w.str(name);
    const std::size_t count = std::min(shapes.size(), static_cast<std::size_t>(kMaxSkinShapes));
    w.u16(static_cast<std::uint16_t>(count)); // u16: kMaxSkinShapes is past a byte
    for (std::size_t i = 0; i < count; ++i)
        writeSkinShape(w, shapes[i]);
    // Always sent, a skin's included: the server knows the kind, and keeps
    // these only for a design that has stats.
    writeCreationStats(w, stats);
    send(w);
}

// Equip the skin.
// Time O(bytes + frames), space O(bytes).
void NetClient::equipSkin(const std::string& id) {
    // Show the check mark as soon as the player picks a skin.
    equippedSkinId_ = id;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::EquipSkin);
    w.str(id);
    send(w);
}

// Delete the skin.
// Time O(bytes + frames), space O(bytes).
void NetClient::deleteSkin(const std::string& id) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::DeleteSkin);
    w.str(id);
    send(w);
}

// Vote the skin.
// Time O(bytes + frames), space O(bytes).
void NetClient::voteSkin(const std::string& id, SkinVote vote) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::VoteSkin);
    w.str(id);
    w.u8(static_cast<std::uint8_t>(vote));
    send(w);
}

// Update the favorite skin.
// Time O(bytes + frames), space O(bytes).
void NetClient::favoriteSkin(const std::string& id, bool favorite) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::FavoriteSkin);
    w.str(id);
    w.boolean(favorite);
    send(w);
}

// Find the skin.
// Time O(items * bytes), space O(1).
const CustomSkin* NetClient::findSkin(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const CustomSkin& skin : skinCatalog_) {
        if (skin.id == id) return &skin;
    }
    return nullptr;
}

// Get the skin vote.
// Time O(bytes), space O(1) (expected).
SkinVote NetClient::skinVote(const std::string& id) const {
    const auto found = skinVotes_.find(id);
    return found == skinVotes_.end() ? SkinVote::None : found->second;
}

// Check for a favorite skin.
// Time O(bytes), space O(1) (expected).
bool NetClient::isFavoriteSkin(const std::string& id) const {
    return favoriteSkins_.count(id) != 0;
}

// Handle the skin catalog message.
// Time O(skins + items * bytes + T), space O(n + S) (including readCustomSkin() and rememberSkins()).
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
    for (std::uint16_t i = 0; i < favoriteCount && reader.ok(); ++i)
        favorites.insert(reader.str());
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
/// Read the skins.
/// Time O(items + skins + T), space O(skins + items + S) (including readCustomSkin()).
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
/// Erase the skin.
/// Time O(skins * bytes), space O(1).
bool eraseSkin(std::vector<CustomSkin>& skins, const std::string& id) {
    const auto gone =
        // Choose which skins to remove.
        // Callback time O(bytes), space O(1).
        std::remove_if(skins.begin(), skins.end(), [&](const CustomSkin& s) { return s.id == id; });
    const bool found = gone != skins.end();
    skins.erase(gone, skins.end());
    return found;
}

} // namespace

// Forget the skin requests.
// Time O(strings), space O(1).
void NetClient::forgetSkinRequests() {
    skinBrowse_ = SkinBrowse{};
    browseStarted_ = false;
    browseRetryAtMillis_ = 0;
    skinAskedAt_.clear();
}

// Remember the skins.
// Time O(n^2), space O(strings + items + skins) (expected, amortized).
void NetClient::rememberSkins(std::vector<CustomSkin> skins) {
    if (skins.empty()) return;
    std::unordered_map<std::string, std::size_t> at;
    at.reserve(skinCatalog_.size());
    for (std::size_t i = 0; i < skinCatalog_.size(); ++i)
        at.emplace(skinCatalog_[i].id, i);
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

// Update the browse skins.
// Time O(bytes + frames), space O(bytes).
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

// Handle the skin page message.
// Time O(skins * bytes + T), space O(skins + S) (including readSkins() and rememberSkins()).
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
    reader.u32(); // offset: where the page started in the server's list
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
    for (const CustomSkin& skin : skinBrowse_.skins)
        listed.insert(skin.id);
    for (const CustomSkin& skin : skins) {
        if (listed.insert(skin.id).second) skinBrowse_.skins.push_back(skin);
    }
    // An empty page is the end, whatever the count said: asking again for it
    // would only bring back another.
    if (skins.empty()) skinBrowse_.total = static_cast<std::uint32_t>(skinBrowse_.skins.size());
    rememberSkins(std::move(skins));
}

// Handle the skins fetched message.
// Time O(items + strings * bytes + T), space O(items + S) (including readSkins() and rememberSkins()).
void NetClient::handleSkinsFetched(ByteReader& reader) {
    const std::uint16_t count = reader.u16();
    std::vector<CustomSkin> skins = readSkins(reader, count);
    const std::uint16_t missing = reader.u16();
    std::vector<std::string> gone;
    for (std::uint16_t i = 0; i < missing && reader.ok(); ++i)
        gone.push_back(reader.str());
    if (!reader.ok()) return;
    rememberSkins(std::move(skins));
    for (const std::string& id : gone) {
        skinAskedAt_[id] = std::numeric_limits<double>::infinity();
    }
}

// Request the missing skins.
// Time O(n^3), space O(entities + bytes) (amortized).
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

// Check whether the skin fetch is due.
// Time O(bytes), space O(1) (expected).
bool NetClient::skinFetchDue(const std::string& id, double now) const {
    const auto asked = skinAskedAt_.find(id);
    // Infinity, for a skin that is gone, never comes round again.
    return asked == skinAskedAt_.end() || now - asked->second >= kSkinRetryMillis;
}

// Send the skin fetch.
// Time O(ids * bytes + frames), space O(bytes) (expected).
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

// Require the skin.
// Time O(n^2), space O(bytes) (expected).
NetClient::SkinPresence NetClient::requireSkin(const std::string& id) {
    if (id.empty()) return SkinPresence::Gone;
    if (findSkin(id) != nullptr) return SkinPresence::Held;
    const auto asked = skinAskedAt_.find(id);
    if (asked != skinAskedAt_.end() && std::isinf(asked->second)) return SkinPresence::Gone;
    const double now = renderClockMillis();
    if (haveSession() && skinFetchDue(id, now)) sendSkinFetch({id}, now);
    return SkinPresence::Unknown;
}

// Handle the skin published message.
// Time O(skins * bytes + T), space O(S) (amortized).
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
    if (!listed && skin.editedAt == 0 && skinBrowse_.loaded && skinBrowse_.kind == skin.kind &&
        skinBrowse_.sort == SkinSort::Newest &&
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

// Handle the creation designs message.
// Time O(items^2 + T), space O(items + S) (amortized).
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
                put = mutableContent().putCreationMob(index, skin.id, entry, retired, skin.stats.drops,
                                                      error, /*relocate=*/true);
            }
            if (put == kInvalidIndex) {
                clientLog(LogLevel::Warning, "[custom] %s design %s at %u: %s", petal ? "petal" : "mob",
                          skin.id.c_str(), static_cast<unsigned>(index), error.c_str());
                // Still a type at that index, so the ones above stay in step.
                if (petal)
                    mutableContent().retireCreationPetal(index, true);
                else
                    mutableContent().retireCreationMob(index, true);
            }
        } else if (petal) {
            mutableContent().retireCreationPetal(index, retired);
        } else {
            mutableContent().retireCreationMob(index, retired);
        }
        creationDesignsChanged_.push_back({petal, index});
    }
}

// Handle the skin deleted message.
// Time O(skins * bytes), space O(1) (expected).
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

// Handle the skin votes message.
// Time O(items * bytes), space O(1).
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

// Handle the skin opinion message.
// Time O(skins * bytes), space O(1) (expected).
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
    if (favorite)
        favoriteSkins_.insert(id);
    else
        favoriteSkins_.erase(id);
    // Unstarred, it leaves the Favorites listing, and the server's: the next
    // page's offset must not count it.
    if (!favorite && skinBrowse_.sort == SkinSort::Favorites && eraseSkin(skinBrowse_.skins, id) &&
        skinBrowse_.total > 0) {
        --skinBrowse_.total;
    }
}

} // namespace flix
