// User-created skins.
//
// The catalog is one shared, public list: anything published renders on every
// screen that sees the author wearing it, which is exactly why nothing a
// client sends is trusted. sanitizeSkin() runs here as well as in the studio,
// and the id, the author and the timestamp are the server's to assign.
//
// Stored as raw JSON under the database's `customSkins` key rather than as a
// typed table, because that key holds the browser build's own skin catalog,
// which existing database files carry: its skins have to load here unchanged.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "server/chat_moderation.h"
#include "server/game_server_internal.h"
#include "server/text.h"
#include "shared/game/constants.h"
#include "shared/game/skin_format.h"
#include "shared/game/skin_likeness.h"

namespace flix {

namespace {

/// The studio's own reply channel. Every outcome the reference reports --
/// success included -- is a chat line from "Skins", not a notice or a toast.
/// Send the skin chat.
/// Time O(bytes + frames), space O(bytes).
void sendSkinChat(net::Connection& connection, const std::string& text) {
    // The studio, not a flower: no bubble over anybody.
    connection.send(chatMessage(net::ChatChannel::System, "Skins", text, 0));
}

/// A guest account, which may play but may not add to the shared catalog.
///
/// The reference tests `/^User\d{8}$/`; this build's guest minting does not
/// zero-pad (client/app_login.cpp), so the digit run is matched at any length rather
/// than at exactly eight -- otherwise the rule would miss the very accounts it
/// exists to stop.
/// Check for a guest name.
/// Time O(items), space O(1).
bool isGuestName(const std::string& name) {
    if (name.size() <= 4 || name.compare(0, 4, "User") != 0) return false;
    for (std::size_t i = 4; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
    }
    return true;
}

/// The studio's starter flower, sampled once. It is the skin everybody starts
/// from, so a publish that looks like it adds nothing to the catalog.
/// Get the starter look.
/// Time O(T), space O(S) (including sampleSkinLook()).
const SkinLook& starterLook() {
    static const SkinLook look = sampleSkinLook(starterSkinShapes());
    return look;
}

/// The catalog, parsed, oldest first: the order that decides which of two
/// look-alikes is the original. Ties -- one millisecond, two publishes -- go to
/// the id, so the answer never depends on the file's key order. Rows the parse
/// leaves without shapes (the browser build's old `data` payloads) are never
/// sent and draw nothing, so they are not anybody's original either.
/// Get the catalog by age.
/// Time O(n log n + T), space O(keys + log skins + S) (amortized).
std::vector<CustomSkin> catalogByAge(const Json& table) {
    std::vector<CustomSkin> skins;
    if (!table.isObject()) return skins;
    for (const std::string& id : table.keys()) {
        CustomSkin skin = skinFromJson(table[id]);
        if (skin.id.empty() || skin.shapes.empty()) continue;
        skins.push_back(std::move(skin));
    }
    // Compare skins by created at and ID.
    // Callback time O(bytes), space O(1).
    std::sort(skins.begin(), skins.end(), [](const CustomSkin& a, const CustomSkin& b) {
        if (a.createdAt != b.createdAt) return a.createdAt < b.createdAt;
        return a.id < b.id;
    });
    return skins;
}

/// PublishSkin's and EditSkin's `u16 shapeCount, { SkinShape }*`. Every shape
/// is read, so the reader stays in step, and at most kMaxSkinShapes are kept.
/// Read the skin shapes.
/// Time O(items + shapes + T), space O(shapes + items + S) (including readSkinShape()).
std::vector<SkinShape> readSkinShapes(ByteReader& reader) {
    const std::uint16_t shapeCount = reader.u16();
    std::vector<SkinShape> shapes;
    shapes.reserve(std::min<std::size_t>(shapeCount, kMaxSkinShapes));
    for (int i = 0; i < shapeCount; ++i) {
        SkinShape shape;
        if (readSkinShape(reader, shape) && shapes.size() < static_cast<std::size_t>(kMaxSkinShapes)) {
            shapes.push_back(std::move(shape));
        }
    }
    return shapes;
}

// Format the number in base 36.
// Time O(iterations * bytes + items), space O(bytes).
std::string base36(std::uint64_t value) {
    static const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
    if (value == 0) return "0";
    std::string out;
    while (value > 0) {
        out += digits[value % 36];
        value /= 36;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

/// Whether a skin's sanitised name may go in the catalogue, where every player
/// reads it. If not, the author is told and the log says why, as for a chat line.
/// Check whether the skin name is allowed.
/// Time O(bytes + T), space O(S).
bool skinNameAllowed(const Session& session, net::Connection& connection, const std::string& name,
                     const ChatTerms& terms) {
    const std::string word = blockedWordInName(name, terms);
    if (word.empty()) return true;
    std::printf("[names] refused the skin name \"%s\" from %s (\"%s\")\n", name.c_str(),
                session.username.c_str(), word.c_str());
    sendSkinChat(connection, "That skin name is not allowed. Pick another.");
    return false;
}

/// A skin as a publish or an edit posts it, sanitised (sanitizeSkin) and its
/// name allowed -- or false, with the author told why not. A Petal or a Mob's
/// description is read by every player too, so it is held to the name's rule.
/// Check the postable skin.
/// Time O(bytes + T), space O(S).
bool postableSkin(const Session& session, net::Connection& connection, const std::string& name,
                  const std::vector<SkinShape>& shapes, SkinKind kind, const CreationStats& stats,
                  const ChatTerms& terms, SkinCheck& out) {
    out = sanitizeSkin(name, shapes, kind);
    if (!out.ok()) {
        sendSkinChat(connection, out.error);
        return false;
    }
    if (!skinNameAllowed(session, connection, out.name, terms)) return false;
    if (kind == SkinKind::Skin || stats.description.empty()) return true;
    const std::string word = blockedWordInName(stats.description, terms);
    if (word.empty()) return true;
    std::printf("[names] refused a %s description from %s (\"%s\")\n", skinKindName(kind),
                session.username.c_str(), word.c_str());
    sendSkinChat(connection, "That description is not allowed. Write another.");
    return false;
}

/// The kind a catalogue row holds: a Skin for a row that says nothing, as
/// every row from before designs could be petals and mobs does. A kind this
/// build does not know is none of the three, so no listing shows it and
/// nobody can wear it (skinFromJson leaves such a row without shapes).
/// Get the row kind.
/// Time O(bytes + log fields), space O(bytes).
SkinKind rowKind(const Json& row) {
    SkinKind kind = SkinKind::Skin;
    if (!parseSkinKind(row["kind"].asString(), kind)) {
        return static_cast<SkinKind>(kSkinKindCount);
    }
    return kind;
}

/// Whether the account has starred skin `id`.
/// Check for a favorite.
/// Time O(bytes + skins), space O(1).
bool isFavorite(const PlayerRecord& record, const std::string& id) {
    return std::find(record.favoriteSkins.begin(), record.favoriteSkins.end(), id) !=
           record.favoriteSkins.end();
}

constexpr const char* kSkinGone = "That skin no longer exists.";

} // namespace

// Send the skin catalog.
// Time O(n^2 + T), space O(bytes + S).
void GameServer::sendSkinCatalog(Session& session, net::Connection& connection) {
    sendPollState(session, connection);
    // storedTable, not rawTable: this only reads, and rawTable drops the
    // table's cached text (Database::Table). Sent on every sign-in, that made
    // the next save re-dump every custom skin -- the 370 ms `persist` ticks.
    const Json& skins = database_.storedTable("customSkins");
    const PlayerRecord& record = database_.progress(session.userId);

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SkinCatalog));
    // Advisory only: it decides whether the takedown button is drawn and
    // whether the chat autocomplete offers the /admin and /mod rows. Every
    // delete, and every admin or moderator command, is re-checked server-side
    // regardless of what the client believes -- so a temporary grant may
    // safely raise it, which is how a grantee's console appears without them
    // logging out and back in.
    std::uint8_t standing = 0;
    if (effectiveAdmin(session)) standing |= net::StandingAdmin;
    if (chatModerator(session)) standing |= net::StandingChatModerator;
    w.u8(standing);
    w.str(record.equippedSkinId);

    // Only the skin this account wears. The catalogue no longer fits a frame
    // (a client drops any past kMaxFrameBytes), and nobody needs all of it:
    // the Browse tab pages it in (handleBrowseSkins), and a client asks for
    // the skins on the flowers it sees (handleFetchSkins). This one is sent
    // so the player's own flower and the studio's Equipped state are right
    // from the first frame.
    const CustomSkin worn = skinFromJson(skins[record.equippedSkinId]);
    if (!worn.id.empty() && !worn.shapes.empty()) {
        CustomSkin skin = worn;
        fillTally(skin);
        w.u16(1);
        writeCustomSkin(w, skin);
    } else {
        w.u16(0);
    }

    // The account's own votes and favourites: only skins still in the
    // catalogue, so a dead id never lights a card.
    std::uint16_t voteCount = 0;
    const std::size_t votesAt = w.reserveU16();
    for (const auto& [id, vote] : record.skinVotes) {
        if (voteCount == 0xFFFF || !skins[id].isObject()) continue;
        w.str(id);
        w.u8(static_cast<std::uint8_t>(vote));
        ++voteCount;
    }
    w.patchU16(votesAt, voteCount);
    std::uint16_t favoriteCount = 0;
    const std::size_t favoritesAt = w.reserveU16();
    for (const std::string& id : record.favoriteSkins) {
        if (favoriteCount == 0xFFFF || !skins[id].isObject()) continue;
        w.str(id);
        ++favoriteCount;
    }
    w.patchU16(favoritesAt, favoriteCount);
    connection.send(w);
}

namespace {

/// A Browse row: what the sort and the search read, without the shapes.
struct BrowseRow {
    const std::string* key = nullptr;
    double createdAt = 0;
    std::int64_t score = 0;
    std::uint32_t likes = 0;
};

/// The frame budget a reply's skins are packed into, under kMaxFrameBytes
/// with room to spare for the rest of the reply.
constexpr std::size_t kSkinFrameBudget = net::kMaxFrameBytes - 64 * 1024;

} // namespace

// Handle the browse skins message.
// Time O(n^2 + T), space O(n + S) (expected, amortized).
void GameServer::handleBrowseSkins(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::uint32_t token = reader.u32();
    const std::uint8_t sortByte = reader.u8();
    const std::string search = reader.str();
    const std::uint32_t offset = reader.u32();
    const std::uint8_t kindByte = reader.u8();
    if (!reader.ok() || !session.authenticated()) return;
    if (sortByte > static_cast<std::uint8_t>(SkinSort::Favorites)) return;
    if (kindByte >= kSkinKindCount) return;
    const auto sort = static_cast<SkinSort>(sortByte);
    const auto kind = static_cast<SkinKind>(kindByte);

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SkinPage));
    w.u32(token);
    // Answered either way: a client left waiting on a dropped request would
    // never load the next page.
    if (!spend(session.requestAllowance)) {
        w.u8(1);
        connection.send(w);
        return;
    }
    w.u8(0);

    // Read-only, so storedTable: see sendSkinCatalog. Rows are filtered and
    // sorted by the few fields that decide it; only the page's own skins are
    // parsed whole.
    const Json& skins = database_.storedTable("customSkins");
    const std::string needle = skinSearchNeedle(search);
    // The const lookup: progress() would drop the account row's cached text.
    std::unordered_set<std::string> starred;
    if (sort == SkinSort::Favorites) {
        const PlayerRecord* record = std::as_const(database_).findProgress(session.userId);
        if (record != nullptr) {
            starred.insert(record->favoriteSkins.begin(), record->favoriteSkins.end());
        }
    }
    std::vector<BrowseRow> rows;
    rows.reserve(sort == SkinSort::Favorites ? starred.size() : skins.size());
    for (const std::string& key : skins.keys()) {
        if (sort == SkinSort::Favorites && starred.count(key) == 0) continue;
        const Json& row = skins[key];
        // As catalogByAge: a row without an id or shapes is never sent.
        if (!row.isObject() || row["id"].asString().empty()) continue;
        if (!row["shapes"].isArray() || row["shapes"].size() == 0) continue;
        if (rowKind(row) != kind) continue;
        if (!skinMatchesSearch(row["name"].stringRef(), row["author"].stringRef(), needle)) {
            continue;
        }
        BrowseRow entry;
        entry.key = &key;
        entry.createdAt = row["createdAt"].asDouble(0.0);
        if (sort == SkinSort::Top) {
            const SkinTally tally = skinTally(key);
            entry.likes = tally.likes;
            entry.score = static_cast<std::int64_t>(tally.likes) - tally.dislikes;
        }
        rows.push_back(entry);
    }
    // A total order, ties broken by id, so the pages of one listing never
    // overlap or skip whatever request they arrive in.
    // Compare rows by score and likes.
    // Callback time O(bytes), space O(1).
    std::sort(rows.begin(), rows.end(), [sort](const BrowseRow& a, const BrowseRow& b) {
        if (sort == SkinSort::Top) {
            if (a.score != b.score) return a.score > b.score;
            if (a.likes != b.likes) return a.likes > b.likes;
        }
        if (a.createdAt != b.createdAt) return a.createdAt > b.createdAt;
        return *a.key > *b.key;
    });

    w.u32(static_cast<std::uint32_t>(rows.size()));
    w.u32(offset);
    const std::size_t countAt = w.reserveU16();
    std::uint16_t count = 0;
    for (std::size_t i = offset; i < rows.size() && count < kSkinPageSize; ++i) {
        CustomSkin skin = skinFromJson(skins[*rows[i].key]);
        fillTally(skin);
        const std::size_t before = w.size();
        writeCustomSkin(w, skin);
        // Always the first, so a page moves on: no single skin comes near
        // the budget (kMaxSkinShapes caps it at ~64 KB).
        if (w.size() > kSkinFrameBudget && count > 0) {
            w.buffer().resize(before);
            break;
        }
        ++count;
    }
    w.patchU16(countAt, count);
    connection.send(w);
}

// Handle a request to fetch skins.
// Time O(n^2 + T), space O(n + S) (amortized).
void GameServer::handleFetchSkins(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::uint8_t asked = reader.u8();
    std::vector<std::string> ids;
    for (int i = 0; i < asked; ++i) {
        std::string id = reader.str();
        if (static_cast<int>(ids.size()) < kMaxSkinFetch) ids.push_back(std::move(id));
    }
    if (!reader.ok() || !session.authenticated() || ids.empty()) return;
    // Unanswered when the budget is spent: the client asks again a few
    // seconds later for whatever it still lacks.
    if (!spend(session.requestAllowance)) return;

    const Json& skins = database_.storedTable("customSkins");
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SkinsFetched));
    const std::size_t countAt = w.reserveU16();
    std::uint16_t count = 0;
    std::vector<const std::string*> missing;
    for (const std::string& id : ids) {
        CustomSkin skin = skinFromJson(skins[id]);
        if (skin.id.empty() || skin.shapes.empty()) {
            missing.push_back(&id);
            continue;
        }
        fillTally(skin);
        // kMaxSkinFetch full-size skins can pass the budget; the reply stops at it. An id
        // left out regardless is neither sent nor missing, and asked again.
        const std::size_t before = w.size();
        writeCustomSkin(w, skin);
        if (w.size() > kSkinFrameBudget) {
            w.buffer().resize(before);
            break;
        }
        ++count;
    }
    w.patchU16(countAt, count);
    w.u16(static_cast<std::uint16_t>(missing.size()));
    for (const std::string* id : missing)
        w.str(*id);
    connection.send(w);
}

// Handle a request to publish a skin.
// Time O(n^2 + T), space O(bytes + S) (expected).
void GameServer::handlePublishSkin(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string name = reader.str();
    const std::vector<SkinShape> shapes = readSkinShapes(reader);
    const std::uint8_t kindByte = reader.u8();
    if (!reader.ok() || !session.authenticated() || kindByte >= kSkinKindCount) return;
    const auto kind = static_cast<SkinKind>(kindByte);
    CreationStats stats;
    if (kind != SkinKind::Skin) {
        if (!readCreationStats(reader, stats)) return;
        stats = sanitizeCreationStats(kind, stats);
    }
    const std::string noun = skinKindName(kind);

    // Three clicks' worth of the request budget: every attempt, refused or
    // not, rasterises the skin and compares it with the whole catalogue, and
    // one that lands is broadcast to every player.
    if (!spend(session.requestAllowance, 3.0)) {
        sendSkinChat(connection, "You are publishing too quickly. Wait a few seconds.");
        return;
    }
    if (isGuestName(session.username)) {
        sendSkinChat(connection, "Create a (non-guest) account to publish " + noun + "s.");
        return;
    }
    SkinCheck check;
    if (!postableSkin(session, connection, name, shapes, kind, stats, database_.chatTerms(), check)) {
        return;
    }

    // Read through storedTable, and the mutable table taken only for the
    // write at the end: rawTable drops the catalogue's cached text, and every
    // refusal below used to cost the next save a re-dump of every skin. (A
    // const view also keeps Json's non-const operator[] from CREATING the key
    // a lookup misses.)
    const Json& stored = database_.storedTable("customSkins");
    // Authors are matched case-blind, as the reference matches them: the
    // account "Rose" and the author string "rose" are one person.
    const std::string me = lowerCase(session.username);
    // Per kind: a player's petal designs do not use up their skins.
    int mine = 0;
    for (const std::string& id : stored.keys()) {
        if (lowerCase(stored[id]["author"].asString()) == me && rowKind(stored[id]) == kind) ++mine;
    }
    if (mine >= kMaxSkinsPerUser) {
        sendSkinChat(connection, "You've reached the limit of " + std::to_string(kMaxSkinsPerUser) +
                                     " published " + noun + "s. Delete one first.");
        return;
    }

    // Last, because it is the one check that costs anything: the cheap
    // refusals above never sample a thing.
    SkinLook look = sampleSkinLook(check.shapes);
    if (const std::string refusal = skinLookRefusal(look, kind, me, {}, "publishing");
        !refusal.empty()) {
        sendSkinChat(connection, refusal);
        return;
    }

    CustomSkin skin;
    // Time plus a random tail, as the reference mints it: the clock alone
    // collides when two players publish in the same millisecond.
    skin.id = "sk_" + base36(static_cast<std::uint64_t>(database_.nowMillis())) + "_" +
              base36(rng_.next() % 2176782336ull);
    skin.name = check.name;
    skin.author = session.username;
    skin.shapes = check.shapes;
    skin.kind = kind;
    if (kind != SkinKind::Skin) skin.stats = stats;
    skin.createdAt = static_cast<double>(database_.nowMillis());
    database_.rawTable("customSkins")[skin.id] = skinToJson(skin);
    database_.markDirty();
    skinLooks_[skin.id] = CachedSkinLook{skinShapesHash(skin.shapes), std::move(look)};

    broadcastSkin(skin);
    if (kind != SkinKind::Skin && !gateway_ && !shard_) {
        std::string problem;
        if (putCreationDesign(skin, &problem)) {
            sendSkinChat(connection,
                         "Published \"" + skin.name + "\". It's now in the Browse tab, and " +
                             (kind == SkinKind::Mob
                                  ? "it spawns in the Custom mode."
                                  : "a mob design can drop it in the Custom mode (its Drops view)."));
            if (!problem.empty()) sendSkinChat(connection, "Its JSON, though: " + problem);
            return;
        }
        if (!problem.empty()) {
            sendSkinChat(connection, "Published \"" + skin.name +
                                         "\" to the Browse tab, but it can't join the Custom "
                                         "mode: " +
                                         problem);
            return;
        }
    }
    sendSkinChat(connection, "Published \"" + skin.name + "\". It's now in the Browse tab.");
}

// Handle a request to edit a skin.
// Time O(log fields + bytes + T), space O(bytes + S) (expected).
void GameServer::handleEditSkin(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string id = reader.str();
    const std::string name = reader.str();
    const std::vector<SkinShape> shapes = readSkinShapes(reader);
    CreationStats sentStats;
    if (!readCreationStats(reader, sentStats)) return;
    if (!reader.ok() || !session.authenticated()) return;

    // Billed as a publish is: an edit that lands is sampled, compared with
    // the catalogue and broadcast exactly as one is.
    if (!spend(session.requestAllowance, 3.0)) {
        sendSkinChat(connection, "You are saving too quickly. Wait a few seconds.");
        return;
    }
    // storedTable until the write, for the reason handlePublishSkin gives.
    const Json& stored = database_.storedTable("customSkins");
    if (!stored[id].isObject()) {
        sendSkinChat(connection, kSkinGone);
        return;
    }
    CustomSkin skin = skinFromJson(stored[id]);
    // The author only. An admin may take anyone's skin down, but not redraw
    // it and leave the author's name on it. Case-blind, as every author
    // match is.
    const std::string me = lowerCase(session.username);
    if (lowerCase(skin.author) != me) {
        sendSkinChat(connection, "You can only edit your own skins.");
        return;
    }
    // The kind is the stored one: an edit redraws a petal design, it does not
    // turn it into a skin.
    const CreationStats stats =
        skin.kind == SkinKind::Skin ? CreationStats{} : sanitizeCreationStats(skin.kind, sentStats);
    SkinCheck check;
    if (!postableSkin(session, connection, name, shapes, skin.kind, stats, database_.chatTerms(),
                      check)) {
        return;
    }

    // A rename keeps the picture, which is in the catalogue already, so only
    // new shapes are sampled -- and compared with every skin but this one.
    const bool reshaped = skinShapesHash(check.shapes) != skinShapesHash(skin.shapes);
    const bool restated = skin.kind != SkinKind::Skin && stats != skin.stats;
    if (!reshaped && !restated && check.name == skin.name) {
        sendSkinChat(connection, "\"" + skin.name + "\" has no changes to save.");
        return;
    }
    std::optional<SkinLook> look;
    if (reshaped) {
        look = sampleSkinLook(check.shapes);
        if (const std::string refusal = skinLookRefusal(*look, skin.kind, me, id, "saving");
            !refusal.empty()) {
            sendSkinChat(connection, refusal);
            return;
        }
    }

    // Id, author and createdAt stay -- the age is what decides which of two
    // look-alikes is the original -- and so do the votes and stars, which
    // are on the voters' rows. editedAt only ever moves forward: it is what
    // a client's baked picture of the old shapes is keyed on.
    skin.name = check.name;
    skin.shapes = check.shapes;
    if (skin.kind != SkinKind::Skin) skin.stats = stats;
    skin.editedAt = std::max(static_cast<double>(database_.nowMillis()), skin.editedAt + 1.0);
    database_.rawTable("customSkins")[id] = skinToJson(skin);
    database_.markDirty();
    if (look) skinLooks_[id] = CachedSkinLook{skinShapesHash(skin.shapes), std::move(*look)};

    // The client replaces its whole copy, tally included.
    fillTally(skin);
    broadcastSkin(skin);
    // The Custom mode's petal or mob of it changes in place: same index, new
    // numbers.
    std::string problem;
    if (skin.kind != SkinKind::Skin && !gateway_ && !shard_ && !putCreationDesign(skin, &problem) &&
        !problem.empty()) {
        sendSkinChat(connection,
                     "Saved \"" + skin.name + "\", but it can't join the Custom mode: " + problem);
        return;
    }
    sendSkinChat(connection, "Saved \"" + skin.name + "\".");
    if (!problem.empty()) sendSkinChat(connection, "Its JSON, though: " + problem);
}

// Fill the tally.
// Time O(n^3), space O(1).
void GameServer::fillTally(CustomSkin& skin) {
    const SkinTally tally = skinTally(skin.id);
    skin.likes = tally.likes;
    skin.dislikes = tally.dislikes;
}

// Broadcast the skin.
// Time O(T), space O(S) (including writeCustomSkin() and broadcastToAuthenticated()).
void GameServer::broadcastSkin(const CustomSkin& skin) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SkinPublished));
    writeCustomSkin(w, skin);
    // Everyone, not just the author: a skin nobody else has cannot be drawn on
    // the player wearing it.
    broadcastToAuthenticated(w);
}

// Get the skin look refusal.
// Time O(bytes + T), space O(bytes + S).
std::string GameServer::skinLookRefusal(const SkinLook& look, SkinKind kind, const std::string& me,
                                        const std::string& exceptId, const char* verb) {
    // The starter flower is only the starter of a skin: a petal or a mob
    // design starts from a board of its own.
    if (kind == SkinKind::Skin && skinsLookAlikeLinedUp(look, starterLook())) {
        return std::string("That's the starter flower. Change it a bit more before ") + verb + ".";
    }
    const std::optional<CustomSkin> original = findSimilarSkin(look, kind, exceptId);
    if (!original) return {};
    if (lowerCase(original->author) == me) {
        return "That looks just like your \"" + original->name +
               "\". Change it a bit more, or delete that one first.";
    }
    return "That looks just like \"" + original->name + "\" by " + original->author +
           ". Change it a bit more before " + verb + ".";
}

// Handle a request to equip a skin.
// Time O(log fields + bytes + frames), space O(bytes).
void GameServer::handleEquipSkin(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string id = reader.str();
    if (!reader.ok() || !session.authenticated()) return;

    // Read-only, so storedTable: see sendSkinCatalog.
    const Json& catalog = database_.storedTable("customSkins");
    if (!id.empty() && !catalog[id].isObject()) {
        sendSkinChat(connection, kSkinGone);
        return;
    }
    // A petal or a mob design is a picture of one, not something a flower
    // can wear: it would draw as that petal standing in for the flower.
    if (!id.empty() && rowKind(catalog[id]) != SkinKind::Skin) {
        sendSkinChat(connection, "Only skins can be worn.");
        return;
    }

    PlayerRecord& record = database_.progress(session.userId);
    record.equippedSkinId = id;
    database_.markDirty();
    if (session.playing() && world_.isAlive(session.entity)) {
        // Onto the live body too, or the change waits for the next respawn:
        // the snapshot reads the component, never the account row.
        PlayerVisuals& visuals = world_.ensure<PlayerVisuals>(session.entity);
        visuals.equippedSkinId = id;
    }
}

// Handle a request to delete a skin.
// Time O(log fields + bytes + T), space O(bytes + S) (expected).
void GameServer::handleDeleteSkin(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string id = reader.str();
    if (!reader.ok() || !session.authenticated()) return;

    // Checked through storedTable, and only a delete that will happen takes
    // the mutable table: rawTable drops the catalogue's cached text, so a
    // refused delete -- a name that does not exist, a skin that is not yours
    // -- used to cost the next save a re-dump of every custom skin.
    const Json& stored = database_.storedTable("customSkins");
    if (!stored[id].isObject()) return;
    const std::string author = stored[id]["author"].asString();
    const std::string name = stored[id]["name"].asString();

    // Case-blind, as when the skin was counted against its author's limit.
    const bool owner = lowerCase(author) == lowerCase(session.username);
    if (!session.admin && !owner) {
        sendSkinChat(connection, "You can only take down your own skins.");
        return;
    }
    database_.rawTable("customSkins").erase(id);
    skinLooks_.erase(id);
    forgetSkinOpinions({id});
    retireCreationDesign(id);
    database_.markDirty();

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SkinDeleted));
    w.str(id);
    broadcastToAuthenticated(w);
    sendSkinChat(connection,
                 owner ? "Deleted \"" + name + "\"." : "Took down \"" + name + "\" by " + author + ".");
}

// Get the catalog skin look.
// Time O(bytes + T), space O(S) (expected).
const SkinLook& GameServer::catalogSkinLook(const CustomSkin& skin) {
    const std::uint64_t hash = skinShapesHash(skin.shapes);
    auto found = skinLooks_.find(skin.id);
    if (found == skinLooks_.end() || found->second.shapesHash != hash) {
        found = skinLooks_.insert_or_assign(skin.id, CachedSkinLook{hash, sampleSkinLook(skin.shapes)})
                    .first;
    }
    return found->second.look;
}

// Find the similar skin.
// Time O(n^2 + T), space O(S) (expected).
std::optional<CustomSkin> GameServer::findSimilarSkin(const SkinLook& look, SkinKind kind,
                                                      const std::string& exceptId) {
    const Json& table = database_.storedTable("customSkins");
    // Forget the looks of skins that are gone, whoever took them down -- the
    // admin editor erases rows without coming through here.
    for (auto it = skinLooks_.begin(); it != skinLooks_.end();) {
        it = table.isObject() && table.contains(it->first) ? std::next(it) : skinLooks_.erase(it);
    }
    for (CustomSkin& skin : catalogByAge(table)) {
        if (skin.id == exceptId || skin.kind != kind) continue;
        if (skinsLookSimilar(look, catalogSkinLook(skin))) return std::move(skin);
    }
    return std::nullopt;
}

// Combine the look alike skins.
// Time O(n^2 + T), space O(n + S) (expected, amortized).
void GameServer::foldLookAlikeSkins() {
    const std::vector<CustomSkin> skins = catalogByAge(database_.storedTable("customSkins"));
    // Copy id -> the id it folds into, "" for the starter flower.
    std::unordered_map<std::string, std::string> foldedInto;
    std::vector<const CustomSkin*> originals;
    for (const CustomSkin& skin : skins) {
        const SkinLook& look = catalogSkinLook(skin);
        const CustomSkin* original = nullptr;
        // As publishing judges them: the starter is a skin's alone, and a
        // design is only ever a copy of another of its own kind.
        const bool starter = skin.kind == SkinKind::Skin && skinsLookAlike(look, starterLook());
        if (!starter) {
            // Against the originals only, never a copy: A, then B like A, then
            // C like B but not like A is two skins, not one.
            for (const CustomSkin* candidate : originals) {
                if (candidate->kind != skin.kind) continue;
                if (skinsLookAlike(look, catalogSkinLook(*candidate))) {
                    original = candidate;
                    break;
                }
            }
            if (original == nullptr) {
                originals.push_back(&skin);
                continue;
            }
        }
        foldedInto[skin.id] = original != nullptr ? original->id : std::string();
        if (original != nullptr) {
            std::printf("[skins] folded \"%s\" by %s (%s) into \"%s\" by %s (%s)\n", skin.name.c_str(),
                        skin.author.c_str(), skin.id.c_str(), original->name.c_str(),
                        original->author.c_str(), original->id.c_str());
        } else {
            std::printf("[skins] removed \"%s\" by %s (%s): it is the starter flower\n",
                        skin.name.c_str(), skin.author.c_str(), skin.id.c_str());
        }
    }
    if (foldedInto.empty()) return;

    Json& catalog = database_.rawTable("customSkins");
    std::unordered_set<std::string> gone;
    for (const auto& fold : foldedInto) {
        catalog.erase(fold.first);
        skinLooks_.erase(fold.first);
        gone.insert(fold.first);
    }
    // Votes on a copy are not moved to its original: a like was for the copy
    // somebody saw, and one account can have voted on both.
    forgetSkinOpinions(gone);
    // Offline accounts too: a row still naming a copy would come back to a
    // skin that no longer exists, which draws as the plain flower.
    int rehomed = 0;
    for (const std::string& userId : database_.playerIds()) {
        const PlayerRecord* record = database_.findProgress(userId);
        if (record == nullptr || record->equippedSkinId.empty()) continue;
        const auto fold = foldedInto.find(record->equippedSkinId);
        if (fold == foldedInto.end()) continue;
        database_.progress(userId).equippedSkinId = fold->second;
        ++rehomed;
    }
    database_.markDirty();
    std::printf("[skins] folded %zu look-alike skin(s); %d account(s) moved onto the "
                "original\n",
                foldedInto.size(), rehomed);
}

// Get the skin tally.
// Time O(n^3), space O(1) (expected).
GameServer::SkinTally GameServer::skinTally(const std::string& id) {
    if (skinTalliesStale_) {
        // Read-only, so the const lookups: a recount must not drop every
        // row's cached text and have the next save re-dump the users table.
        skinTallies_.clear();
        const Database& accounts = database_;
        for (const std::string& userId : accounts.playerIds()) {
            const PlayerRecord* record = accounts.findProgress(userId);
            if (record == nullptr) continue;
            for (const auto& [skinId, vote] : record->skinVotes) {
                SkinTally& tally = skinTallies_[skinId];
                if (vote == SkinVote::Like)
                    ++tally.likes;
                else if (vote == SkinVote::Dislike)
                    ++tally.dislikes;
            }
        }
        skinTalliesStale_ = false;
    }
    const auto found = skinTallies_.find(id);
    return found == skinTallies_.end() ? SkinTally{} : found->second;
}

// Move the skin vote.
// Time O(bytes), space O(1) (expected).
void GameServer::moveSkinVote(const std::string& id, SkinVote before, SkinVote after) {
    if (before == after) return;
    SkinTally& tally = skinTallies_[id];
    if (before == SkinVote::Like && tally.likes > 0) --tally.likes;
    if (before == SkinVote::Dislike && tally.dislikes > 0) --tally.dislikes;
    if (after == SkinVote::Like) ++tally.likes;
    if (after == SkinVote::Dislike) ++tally.dislikes;
}

// Broadcast the skin tally.
// Time O(bytes + T), space O(bytes + S).
void GameServer::broadcastSkinTally(const std::string& id) {
    const SkinTally tally = skinTally(id);
    // Everyone, as a publish is: every Browse tab shows the same counts.
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SkinVotes));
    w.str(id);
    w.u32(tally.likes);
    w.u32(tally.dislikes);
    broadcastToAuthenticated(w);
}

// Get the skin vote refusal.
// Time O(bytes + items), space O(bytes).
std::string GameServer::skinVoteRefusal(const std::string& userId) const {
    const PlayerRecord* record = database_.findProgress(userId);
    const int level = record != nullptr ? levelFromTotalXp(record->totalXp).level : 1;
    if (level < kSkinVoteMinLevel) {
        return "Reach level " + std::to_string(kSkinVoteMinLevel) + " to vote on skins.";
    }
    const Account* account = database_.findUserById(userId);
    if (account != nullptr && account->createdAtMillis != 0) {
        const std::int64_t age = database_.nowMillis() - account->createdAtMillis;
        if (age < kSkinVoteMinAccountAgeMillis) {
            const std::int64_t hour = 60LL * 60 * 1000;
            const std::int64_t hours = (kSkinVoteMinAccountAgeMillis - age + hour - 1) / hour;
            return "Your account can vote on skins once it is a day old (in about " +
                   std::to_string(hours) + (hours == 1 ? " hour)." : " hours).");
        }
    }
    return {};
}

// Describe the skin votes.
// Time O(n^2 log n + T), space O(n + S) (amortized).
std::vector<std::string> GameServer::describeSkinVotes(const std::string& query) {
    std::vector<std::string> lines;
    const Json& catalog = database_.storedTable("customSkins");
    std::string id;
    if (catalog[query].isObject()) {
        id = query;
    } else {
        std::vector<std::string> named;
        for (const std::string& key : catalog.keys()) {
            if (lowerCase(catalog[key]["name"].asString()) == lowerCase(query)) named.push_back(key);
        }
        if (named.empty()) {
            lines.push_back("No skin with the id or name \"" + query + "\".");
            return lines;
        }
        if (named.size() > 1) {
            lines.push_back(std::to_string(named.size()) + " skins are called \"" + query +
                            "\"; ask by id:");
            for (const std::string& key : named) {
                lines.push_back("  " + key + " by " + catalog[key]["author"].asString());
            }
            return lines;
        }
        id = named.front();
    }

    // Read-only, so the const lookups.
    struct Voter {
        std::string name;
        std::int64_t createdAtMillis = 0;
        int level = 1;
        std::size_t votes = 0;
        std::size_t dislikes = 0;
    };
    std::vector<Voter> sides[2];
    const Database& db = database_;
    const std::int64_t now = db.nowMillis();
    constexpr std::int64_t kHour = 60LL * 60 * 1000;
    constexpr std::int64_t kWeek = 7 * 24 * kHour;
    std::size_t youngDislikers = 0;
    for (const std::string& userId : db.playerIds()) {
        const PlayerRecord* record = db.findProgress(userId);
        if (record == nullptr) continue;
        const auto vote = record->skinVotes.find(id);
        if (vote == record->skinVotes.end() || vote->second == SkinVote::None) continue;
        const Account* account = db.findUserById(userId);
        Voter voter;
        voter.name = account != nullptr ? account->username : userId;
        voter.createdAtMillis = account != nullptr ? account->createdAtMillis : 0;
        voter.level = levelFromTotalXp(record->totalXp).level;
        for (const auto& entry : record->skinVotes) {
            ++voter.votes;
            if (entry.second == SkinVote::Dislike) ++voter.dislikes;
        }
        const bool like = vote->second == SkinVote::Like;
        if (!like && voter.createdAtMillis != 0 && now - voter.createdAtMillis < kWeek) {
            ++youngDislikers;
        }
        sides[like ? 0 : 1].push_back(std::move(voter));
    }

    const SkinTally tally = skinTally(id);
    lines.push_back("\"" + catalog[id]["name"].asString() + "\" by " +
                    catalog[id]["author"].asString() + " (" + id + "): " + std::to_string(tally.likes) +
                    " like(s), " + std::to_string(tally.dislikes) + " dislike(s); " +
                    std::to_string(youngDislikers) +
                    " of the dislikes are from accounts under a week old.");
    // Describe how long the account has existed.
    // Callback time O(bytes), space O(bytes).
    const auto age = [&](std::int64_t createdAt) -> std::string {
        if (createdAt == 0) return "an old account";
        const std::int64_t hours = std::max<std::int64_t>(0, now - createdAt) / kHour;
        return hours < 48 ? "made " + std::to_string(hours) + "h ago"
                          : "made " + std::to_string(hours / 24) + "d ago";
    };
    constexpr std::size_t kShown = 30;
    for (int side = 0; side < 2; ++side) {
        std::vector<Voter>& voters = sides[side];
        if (voters.empty()) continue;
        // Newest accounts first: a batch of throwaways, made together, lands
        // together at the top, with the same level and the same dislikes.
        // Compare voters by created at time in milliseconds.
        // Callback time O(1), space O(1).
        std::stable_sort(voters.begin(), voters.end(), [](const Voter& a, const Voter& b) {
            return a.createdAtMillis > b.createdAtMillis;
        });
        lines.push_back(side == 0 ? "Likes, newest accounts first:"
                                  : "Dislikes, newest accounts first:");
        for (std::size_t i = 0; i < voters.size() && i < kShown; ++i) {
            const Voter& v = voters[i];
            lines.push_back("  " + v.name + " - level " + std::to_string(v.level) + ", " +
                            age(v.createdAtMillis) + ", " + std::to_string(v.dislikes) + " of " +
                            std::to_string(v.votes) + " vote(s) are dislikes");
        }
        if (voters.size() > kShown) {
            lines.push_back("  and " + std::to_string(voters.size() - kShown) + " more");
        }
    }
    return lines;
}

// Clear the skin votes.
// Time O(n^3 + T), space O(strings + ids + S) (expected).
int GameServer::clearSkinVotes(const std::vector<std::string>& userIds) {
    skinTally({}); // fresh counts, which the steps below move
    int cleared = 0;
    std::unordered_set<std::string> touched;
    std::unordered_set<std::string> voters;
    for (const std::string& userId : userIds) {
        const PlayerRecord* seen = std::as_const(database_).findProgress(userId);
        if (seen == nullptr || seen->skinVotes.empty()) continue;
        for (const auto& [skinId, vote] : seen->skinVotes) {
            moveSkinVote(skinId, vote, SkinVote::None);
            touched.insert(skinId);
            ++cleared;
        }
        database_.progress(userId).skinVotes.clear();
        voters.insert(userId);
    }
    if (cleared == 0) return 0;
    database_.markDirty();

    const Json& catalog = database_.storedTable("customSkins");
    for (const std::string& id : touched) {
        if (catalog[id].isObject()) broadcastSkinTally(id);
    }
    // A cleared account that is online is told where it stands now, so its
    // buttons do not go on showing a vote that is gone.
    for (auto& entry : sessions_) {
        const Session& other = entry.second;
        if (!other.authenticated() || voters.count(other.userId) == 0) continue;
        net::Connection* peer = listener_.find(entry.first);
        if (peer == nullptr) continue;
        for (const std::string& id : touched)
            sendSkinOpinion(other, *peer, id);
    }
    return cleared;
}

// Forget the skin opinions.
// Time O(n^3 log n + T), space O(1) (expected).
void GameServer::forgetSkinOpinions(const std::unordered_set<std::string>& ids) {
    if (ids.empty()) return;
    for (const std::string& id : ids)
        skinTallies_.erase(id);
    bool changed = false;
    // Through the const lookup first, and the mutable one only for the rows
    // that change: progress() drops a row's cached text (Database::Table).
    const Database& accounts = database_;
    for (const std::string& userId : accounts.playerIds()) {
        const PlayerRecord* seen = accounts.findProgress(userId);
        if (seen == nullptr) continue;
        bool touches = false;
        for (const std::string& id : ids) {
            if (seen->skinVotes.count(id) != 0 || isFavorite(*seen, id)) {
                touches = true;
                break;
            }
        }
        if (!touches) continue;
        PlayerRecord& record = database_.progress(userId);
        for (const std::string& id : ids)
            record.skinVotes.erase(id);
        record.favoriteSkins.erase(
            std::remove_if(record.favoriteSkins.begin(), record.favoriteSkins.end(),
                           // Choose which favorite skins to remove.
                           // Callback time O(bytes), space O(1) (expected).
                           [&](const std::string& id) { return ids.count(id) != 0; }),
            record.favoriteSkins.end());
        changed = true;
    }
    if (changed) database_.markDirty();
}

// Send the skin opinion.
// Time O(n log n), space O(bytes).
void GameServer::sendSkinOpinion(const Session& session, net::Connection& connection,
                                 const std::string& id) {
    const PlayerRecord* record = std::as_const(database_).findProgress(session.userId);
    SkinVote vote = SkinVote::None;
    bool favorite = false;
    if (record != nullptr) {
        if (const auto found = record->skinVotes.find(id); found != record->skinVotes.end()) {
            vote = found->second;
        }
        favorite = isFavorite(*record, id);
    }
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SkinOpinion));
    w.str(id);
    w.u8(static_cast<std::uint8_t>(vote));
    w.boolean(favorite);
    connection.send(w);
}

// Handle a request to vote a skin.
// Time O(n log n + T), space O(bytes + S).
void GameServer::handleVoteSkin(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string id = reader.str();
    const std::uint8_t raw = reader.u8();
    if (!reader.ok() || !session.authenticated() || id.empty()) return;
    if (raw > static_cast<std::uint8_t>(SkinVote::Dislike)) return;
    const SkinVote vote = static_cast<SkinVote>(raw);

    // Every refusal still answers with the account's standing, so a client
    // that drew a vote it guessed at is put back to what is stored.
    const Json& catalog = database_.storedTable("customSkins");
    if (!catalog[id].isObject()) {
        sendSkinChat(connection, kSkinGone);
        sendSkinOpinion(session, connection, id);
        return;
    }
    // The same two rules as publishing, for the same reason: a vote is a
    // mark on the shared catalogue. Guests are free to make by the thousand,
    // and an author's own like would be a vote for themselves.
    const Account* account = std::as_const(database_).findUserById(session.userId);
    if (isGuestName(session.username) || (account != nullptr && account->guest)) {
        sendSkinChat(connection, "Create a (non-guest) account to vote on skins.");
        sendSkinOpinion(session, connection, id);
        return;
    }
    if (lowerCase(catalog[id]["author"].asString()) == lowerCase(session.username)) {
        sendSkinChat(connection, "You can't vote on your own skin.");
        sendSkinOpinion(session, connection, id);
        return;
    }
    // A vote's weight is on the catalogue, so it is earned: a level and an
    // account a day old, which a spam account made to dislike-bomb a skin has
    // neither of. Taking a vote back is always allowed.
    if (vote != SkinVote::None) {
        const std::string refusal = skinVoteRefusal(session.userId);
        if (!refusal.empty()) {
            sendSkinChat(connection, refusal);
            sendSkinOpinion(session, connection, id);
            return;
        }
    }

    // Counted (stale or not) BEFORE the row changes, so the step below moves
    // a tally that does not already include this vote.
    skinTally(id);
    const PlayerRecord* seen = std::as_const(database_).findProgress(session.userId);
    SkinVote before = SkinVote::None;
    if (seen != nullptr) {
        if (const auto found = seen->skinVotes.find(id); found != seen->skinVotes.end()) {
            before = found->second;
        }
    }
    if (before != vote) {
        moveSkinVote(id, before, vote);
        PlayerRecord& record = database_.progress(session.userId);
        if (vote == SkinVote::None)
            record.skinVotes.erase(id);
        else
            record.skinVotes[id] = vote;
        database_.markDirty();
    }
    sendSkinOpinion(session, connection, id);
    if (before == vote) return;
    broadcastSkinTally(id);
}

// Handle a request to favorite a skin.
// Time O(n + T), space O(bytes + S) (amortized).
void GameServer::handleFavoriteSkin(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string id = reader.str();
    const bool favorite = reader.boolean();
    if (!reader.ok() || !session.authenticated() || id.empty()) return;

    // A bookmark, so guests may keep one and an author may star their own.
    // Taking one OFF needs no skin behind it: that is how a stale star goes.
    const Json& catalog = database_.storedTable("customSkins");
    const PlayerRecord* seen = std::as_const(database_).findProgress(session.userId);
    const bool has = seen != nullptr && isFavorite(*seen, id);
    if (favorite && !has) {
        if (!catalog[id].isObject()) {
            sendSkinChat(connection, kSkinGone);
        } else if (seen != nullptr &&
                   seen->favoriteSkins.size() >= static_cast<std::size_t>(kMaxFavoriteSkins)) {
            sendSkinChat(connection, "You can keep at most " + std::to_string(kMaxFavoriteSkins) +
                                         " favorites. Unstar one first.");
        } else {
            database_.progress(session.userId).favoriteSkins.push_back(id);
            database_.markDirty();
        }
    } else if (!favorite && has) {
        std::vector<std::string>& list = database_.progress(session.userId).favoriteSkins;
        list.erase(std::remove(list.begin(), list.end(), id), list.end());
        database_.markDirty();
    }
    sendSkinOpinion(session, connection, id);
}

} // namespace flix
