// The database, copied to every server of a cluster.
//
// The gateway's is the database: it is the one written to. Every other server
// is sent all of it when it joins and every change from then on, and keeps
// that on its own disk as a file any build can open -- so losing the gateway's
// machine is losing a machine and not the accounts (cluster::promote).
//
// The first pass sends each row as it stands when its turn comes. Changes
// follow on the same ordered link so the copy ends on every row's last state.
// The changes are gathered for an eighth of a second at a time, because a playing
// flower's row changes most ticks and is many kilobytes long. That is what a
// copy may be behind by. cpp/docs/ARCHITECTURE.md, "Sharding".

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cstdio>

#include "server/cluster/gateway.h"
#include "server/cluster/membership.h"
#include "server/cluster/replication_codec.h"
#include "server/cluster/shard.h"
#include "server/crypto.h"

namespace flix {

using cluster::ToGateway;
using cluster::ToServer;

namespace {

constexpr double kCopyIntervalMillis = 125.0;
/// Budget the first pass by input bytes so compression work stays bounded.
constexpr std::size_t kCopyBatchBytes = 256u << 10;
/// A link with this much waiting is given no more of a first pass.
constexpr std::size_t kCopyBacklogBytes = 2u << 20;
constexpr double kCopySaveIntervalMillis = 30000.0;
constexpr double kCopySaveSliceMillis = 2.0;

enum class CopyRow : std::uint8_t { Erase, Whole, Delta };

// With a known base, omit unchanged rows and send only the changed span.
// Time O(bytes + nodes * log fields), space O(bytes + depth).
bool putRowRef(ByteWriter& w, const Database& database, Database::Part part, const std::string& key,
               std::string* base = nullptr) {
    const auto* text = database.rowTextView(part, key);
    const bool delta = text && base && !base->empty();
    if (delta && *base == *text) return false;
    w.u8(static_cast<std::uint8_t>(part));
    w.str(key);
    w.u8(static_cast<std::uint8_t>(!text ? CopyRow::Erase : delta ? CopyRow::Delta : CopyRow::Whole));
    if (delta)
        cluster::writeRowDelta(w, *base, *text, false); // The batch is compressed once below.
    else if (text)
        w.blob(*text);
    if (base) {
        if (text) *base = *text;
        else base->clear();
    }
    return true;
}

// Batch compression can reuse the repeated fields across accounts. The
// sequence number and the authenticated envelope are still per connection.
ByteWriter packRows(const ByteWriter& rows) {
    ByteWriter block(0);
    cluster::writeBlock(block, {reinterpret_cast<const char*>(rows.data()), rows.size()});
    return block;
}

/// What tells one database from another, and a copy of it from a stranger's.
/// Hashed, since the secret itself is nobody's to find in a second file.
/// Copy the lineage.
/// Time O(bytes + nodes * log fields), space O(bytes + depth).
std::string copyLineage(const Database& copy) {
    std::string secret;
    if (!copy.rowText(Database::Part::Tables, "ipSalt", secret)) return {};
    return crypto::sha256Hex("copy of " + secret);
}

// Look up the database at the given position.
// Time O(bytes), space O(bytes).
bool databaseAt(const std::string& path) {
    for (const char* suffix : {"", ".journal", ".journal.next"}) {
        std::FILE* file = std::fopen((path + suffix).c_str(), "rb");
        if (file == nullptr) continue;
        std::fclose(file);
        return true;
    }
    return false;
}

} // namespace

// -- the gateway -------------------------------------------------------------

// Start copying the gateway database.
// Time O(bytes + T), space O(S).
void GameServer::gwBeginCopy(int slot) {
    Gateway::Server& server = *gateway_->bySlot(slot);
    // There to tell this database's copies by: one not yet made is made now.
    database_.serverSecret();
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(ToServer::CopyBegin));
    gwSend(server.slot, w);
    server.copy = database_.everyRow();
    server.copied = 0;
    server.copySent = server.copyOnDisk = 0;
    server.copying = true;
    gateway_->snapshotPending = true;
    // A first pass can interleave with changes and overwrite their base.
    // Resume deltas only after every replica has completed its first pass.
    for (auto& entry : gateway_->leases)
        entry.second.copiedRow.clear();
    std::printf("[cluster] copying the database to %s (%zu rows)\n", server.name.c_str(),
                server.copy.size());
}

// Process the copies on the gateway.
// Time O(n^2 + T), space O(strings + S) (expected).
void GameServer::gwServiceCopies(double now, bool everything) {
    Gateway& g = *gateway_;
    // Send the prepared message.
    // Callback time O(T), space O(S) (including raw() and gwSend()).
    const auto send = [&](Gateway::Server& server, std::uint16_t count, const ByteWriter& rows) {
        ByteWriter w(rows.size() + 11);
        w.u8(static_cast<std::uint8_t>(ToServer::CopyRows));
        w.u64(++server.copySent);
        w.u16(count);
        w.raw(rows.data(), rows.size());
        gwSend(server.slot, w);
    };

    // Bound compression work across all joining peers. Rotate the first
    // available slot on each pass. Retry congested links on the regular flush.
    if (g.snapshotPending || now >= g.nextCopyMillis || everything) {
        std::array<Gateway::Server*, cluster::kMaxServers + 1> ready{};
        for (auto& entry : g.servers) {
            Gateway::Server& server = entry.second;
            if (!server.copying || server.copy.empty()) continue;
            net::Connection* link = g.door.find(entry.first);
            if (link && (everything || link->backlogBytes() <= kCopyBacklogBytes))
                ready[server.slot] = &server;
        }
        const int start = g.lastCopySlot;
        g.snapshotPending = false;
        bool sent = false;
        for (int i = 0; i < cluster::kMaxServers; ++i) {
            const int slot = 1 + (start + i) % cluster::kMaxServers;
            if (!ready[slot]) continue;
            if (sent && !everything && monotonicMillis() - now >= 2.0) {
                g.snapshotPending = true;
                break;
            }
            Gateway::Server& server = *ready[slot];
            g.lastCopySlot = slot;
            sent = true;
            ByteWriter rows(kCopyBatchBytes + 4096);
            std::uint16_t count = 0;
            while (server.copied < server.copy.size() && rows.size() < kCopyBatchBytes && count < 0xFFFF) {
                const auto& [part, key] = server.copy[server.copied++];
                putRowRef(rows, database_, part, key);
                ++count;
            }
            send(server, count, packRows(rows));
            if (server.copied < server.copy.size()) {
                g.snapshotPending = true;
                continue;
            }
            server.copy.clear();
            server.copy.shrink_to_fit();
            server.copied = 0;
            ByteWriter w;
            w.u8(static_cast<std::uint8_t>(ToServer::CopyComplete));
            w.u64(++server.copySent);
            gwSend(server.slot, w);
        }
    }

    if (now < g.nextCopyMillis && !everything) return;
    g.nextCopyMillis = now + kCopyIntervalMillis;
    const bool commonBase = std::none_of(g.servers.begin(), g.servers.end(), [](const auto& entry) {
        return entry.second.copying && !entry.second.copy.empty();
    });
    ByteWriter rows;
    std::uint16_t count = 0;
    // Write the pending output.
    // Callback time O(servers + T), space O(S).
    const auto flush = [&] {
        if (count == 0) return;
        const ByteWriter block = packRows(rows);
        for (auto& entry : g.servers) {
            if (entry.second.copying) send(entry.second, count, block);
        }
        rows.clear();
        count = 0;
    };
    for (std::size_t part = 0; part < g.changed.size(); ++part) {
        for (const std::string& key : g.changed[part]) {
            const auto table = static_cast<Database::Part>(part);
            std::string* base = nullptr;
            if (commonBase && table == Database::Part::Players) {
                const auto it = g.leases.find(key);
                if (it != g.leases.end()) base = &it->second.copiedRow;
            }
            if (!putRowRef(rows, database_, table, key, base)) continue;
            if (++count == 0xFFFF || rows.size() >= kCopyBatchBytes) flush();
        }
        g.changed[part].clear();
    }
    flush();
}

// Copy the state on the gateway.
// Time O(bytes + servers), space O(bytes).
std::string GameServer::gwCopyState(int slot) const {
    const Gateway::Server& server = *gateway_->bySlot(slot);
    if (server.greeting.local) return "this one";
    if (!server.copying) return "no copy kept";
    if (!server.copy.empty()) {
        return "copying, " + std::to_string(server.copied * 100 / server.copy.size()) + "%";
    }
    const std::uint64_t behind = server.copySent - std::min(server.copySent, server.copyOnDisk);
    return behind == 0
               ? "copied, up to date"
               : "copied, " + std::to_string(behind) + " batch" + (behind == 1 ? "" : "es") + " behind";
}

// -- a server ----------------------------------------------------------------

// Copy the message on the shard.
// Time O(bytes + T), space O(bytes + S).
void GameServer::shCopyMessage(std::uint8_t message, ByteReader& reader) {
    Shard& s = *shard_;
    if (config_.copyPath.empty()) return;
    switch (static_cast<ToServer>(message)) {
        case ToServer::CopyBegin:
            // The last copy's final save, if it has one to make, and then a
            // new one that touches nothing on disk until it is whole.
            s.copy.reset();
            s.copy = std::make_unique<Database>();
            s.copy->openCopy();
            s.copyWhole = false;
            s.copyTaken = s.copyAcked = 0;
            break;
        case ToServer::CopyRows: {
            if (!s.copy) break;
            const std::uint64_t seq = reader.u64();
            const int count = reader.u16();
            std::string block;
            if (seq != s.copyTaken + 1 || !cluster::readBlock(reader, block) || reader.remaining()) {
                s.dialer.disconnect();
                return shLinkLost("invalid copy batch");
            }
            ByteReader rows(reinterpret_cast<const std::byte*>(block.data()), block.size());
            for (int n = count; n > 0; --n) {
                const auto part = static_cast<Database::Part>(rows.u8());
                const std::string key = rows.str();
                const auto kind = static_cast<CopyRow>(rows.u8());
                std::string text;
                if (kind == CopyRow::Whole) text = rows.blob();
                if (!rows.ok() || part > Database::Part::Tables || kind > CopyRow::Delta) {
                    s.dialer.disconnect();
                    return shLinkLost("invalid copy row");
                }
                if (kind == CopyRow::Delta) {
                    const auto* base = part == Database::Part::Players ? s.copy->rowTextView(part, key) : nullptr;
                    if (!base || !cluster::readRowDelta(rows, *base, text)) {
                        s.dialer.disconnect();
                        return shLinkLost("invalid copy delta");
                    }
                }
                if (kind == CopyRow::Erase)
                    s.copy->eraseRow(part, key);
                else
                    s.copy->putRow(part, key, std::move(text));
            }
            if (rows.remaining()) {
                s.dialer.disconnect();
                return shLinkLost("unexpected copy data");
            }
            s.copyTaken = seq;
            break;
        }
        case ToServer::CopyComplete:
            if (!s.copy) break;
            if (reader.u64() != s.copyTaken + 1 || !reader.ok()) {
                s.dialer.disconnect();
                return shLinkLost("incomplete copy");
            }
            ++s.copyTaken;
            s.copyLineage = copyLineage(*s.copy);
            s.copyFiled = false;
            // A database is never written over, only an earlier state of the
            // same one. Whatever else has the name keeps its contents.
            if (!cluster::isCopyOf(config_.copyPath, s.copyLineage) && databaseAt(config_.copyPath)) {
                const std::string aside = cluster::setAside(config_.copyPath);
                if (aside.empty()) {
                    std::fprintf(
                        stderr,
                        "[cluster] no copy is kept: the database at %s could not be moved aside\n",
                        config_.copyPath.c_str());
                    s.copy.reset();
                    break;
                }
                std::printf("[cluster] the database at %s is now %s\n", config_.copyPath.c_str(),
                            aside.c_str());
            }
            s.copyWhole = true;
            s.copy->copyComplete(config_.copyPath);
            s.nextCopySaveMillis = monotonicMillis() + kCopySaveIntervalMillis;
            break;
        default:
            break;
    }
}

// Process the copy on the shard.
// Time O(bytes + T), space O(S).
void GameServer::shServiceCopy(double now) {
    Shard& s = *shard_;
    if (!s.copy || !s.copyWhole) return;
    Database& copy = *s.copy;
    copy.flushJournal();
    if (now >= s.nextCopySaveMillis) {
        s.nextCopySaveMillis = now + kCopySaveIntervalMillis;
        if (!copy.backgroundSaveRunning() && copy.snapshotDue()) copy.beginBackgroundSave();
    }
    const Database::SaveProgress progress = copy.serviceBackgroundSave(kCopySaveSliceMillis);
    if (progress == Database::SaveProgress::Saved) {
        if (!s.copyFiled && !cluster::markCopyOf(config_.copyPath, s.copyLineage)) {
            std::fprintf(stderr, "[cluster] %s.of was not written\n", config_.copyPath.c_str());
        }
        if (!s.copyFiled)
            std::printf("[cluster] the database is copied to %s\n", config_.copyPath.c_str());
        s.copyFiled = true;
        copy.flushJournal();
    } else if (progress == Database::SaveProgress::Failed) {
        std::fprintf(stderr, "[cluster] the database copy was not saved (%s); trying again\n",
                     copy.backgroundSaveError().c_str());
        // Nothing to journal behind until there is a file: soon, then.
        if (!s.copyFiled) s.nextCopySaveMillis = now + 1000.0;
    }
    copy.syncJournal(static_cast<std::int64_t>(now));
    if (s.copyFiled && s.copyAcked != s.copyTaken && !copy.wantsSaveNow()) {
        s.copyAcked = s.copyTaken;
        ByteWriter w;
        w.u8(static_cast<std::uint8_t>(ToGateway::CopyAck));
        w.u64(s.copyAcked);
        shSend(w);
    }
}

} // namespace flix
