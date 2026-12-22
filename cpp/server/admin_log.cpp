// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "server/admin_log.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include "server/durable_file.h"
#include "server/text.h"
#include "shared/core/text.h"
#include "shared/net/bytebuffer.h"

namespace flix {

namespace {

constexpr char kMagic[4] = {'F', 'X', 'A', 'L'};
constexpr std::size_t kHeaderBytes = 8;
/// No body comes near this: four short strings and a command capped at
/// kMaxCommandBytes. A length past it is damage, not a record.
constexpr std::uint32_t kMaxBodyBytes = 16 * 1024;

// Hash the input with FNV-1a.
// Time O(bytes), space O(1).
std::uint32_t fnv1a(const std::string& bytes) {
    std::uint32_t hash = 2166136261u;
    for (const char c : bytes) {
        hash ^= static_cast<std::uint8_t>(c);
        hash *= 16777619u;
    }
    return hash;
}

// Read the value as a string.
// Time O(bytes), space O(bytes).
std::string asString(const ByteWriter& w) {
    return std::string(reinterpret_cast<const char*>(w.data()), w.size());
}

/// `text` cut to at most `max` bytes without splitting a UTF-8 sequence.
/// Get the capped.
/// Time O(bytes), space O(bytes).
std::string capped(const std::string& text, std::size_t max) {
    if (text.size() <= max) return text;
    std::size_t end = max;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
        --end;
    return text.substr(0, end);
}

// Read the whole.
// Time O(bytes^2), space O(bytes).
bool readWhole(const std::string& path, std::string& out, bool& missing) {
    out.clear();
    missing = false;
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        missing = errno == ENOENT;
        return false;
    }
    char chunk[64 * 1024];
    while (const std::size_t got = std::fread(chunk, 1, sizeof chunk, file))
        out.append(chunk, got);
    const bool ok = std::ferror(file) == 0;
    std::fclose(file);
    return ok;
}

} // namespace

// Get the admin command for log.
// Time O(words * bytes + bytes^2), space O(bytes).
std::string adminCommandForLog(const std::string& command) {
    const std::vector<std::string> words = splitWords(command);
    if (words.empty()) return command;
    const std::string verb = lowerCase(words[0]);
    // The database editor's key is its first argument; a cluster's is the
    // one after `key`, unless that is the word asking for a new one or none.
    const bool databaseEditor = verb == "db" || verb == "database" || verb == "db_editor";
    const bool clusterKey = verb == "cluster" && words.size() >= 3 && lowerCase(words[1]) == "key" &&
                            lowerCase(words[2]) != "new" && lowerCase(words[2]) != "off";
    if (clusterKey) return words[0] + " " + words[1] + " ****";
    if (databaseEditor && words.size() >= 2) {
        std::string shown = words[0] + " ****";
        for (std::size_t i = 2; i < words.size(); ++i)
            shown += " " + words[i];
        return shown;
    }
    return command;
}

// Release resources held by the admin log.
// Time O(1), space O(1).
AdminLog::~AdminLog() {
    close();
}

// Find the corresponding file.
// Time O(bytes), space O(bytes).
std::string AdminLog::fileFor(const std::string& databasePath) {
    const std::size_t slash = databasePath.find_last_of('/');
    if (slash == std::string::npos) return kFileName;
    return databasePath.substr(0, slash + 1) + kFileName;
}

// Get the header.
// Time O(bytes), space O(bytes).
std::string AdminLog::header() {
    ByteWriter w;
    w.raw(kMagic, sizeof kMagic);
    w.u16(kVersion);
    w.u16(0);
    return asString(w);
}

// Encode the body.
// Time O(bytes), space O(bytes).
std::string AdminLog::encodeBody(const AdminLogEntry& entry) {
    ByteWriter w;
    w.i64(entry.atMillis);
    w.i8(static_cast<std::int8_t>(entry.tier));
    w.str(entry.username);
    w.str(entry.lentBy);
    w.str(capped(entry.command, kMaxCommandBytes));
    return asString(w);
}

// Encode the record.
// Time O(bytes), space O(bytes).
std::string AdminLog::encodeRecord(const AdminLogEntry& entry) {
    const std::string body = encodeBody(entry);
    ByteWriter w;
    w.u32(static_cast<std::uint32_t>(body.size()));
    w.raw(body.data(), body.size());
    w.u32(fnv1a(body));
    return asString(w);
}

// Keep the admin log.
// Time O(entries), space O(1) (amortized).
void AdminLog::keep(AdminLogEntry entry) {
    entries_.push_back(std::move(entry));
    while (entries_.size() > kKeptInMemory)
        entries_.pop_front();
}

// Open the admin log.
// Time O(bytes^2 + bytes * entries), space O(bytes).
bool AdminLog::open(const std::string& path, std::string& noteOut) {
    close();
    entries_.clear();
    noteOut.clear();
    path_ = path;

    std::string bytes;
    bool missing = false;
    const bool read = readWhole(path, bytes, missing);
    if (!read && !missing) {
        noteOut = path + ": cannot be read; admin commands are logged in memory only";
        return false;
    }

    // How much of the file is whole: the header and every record up to the
    // first one that does not hold together.
    std::size_t good = 0;
    if (read && !bytes.empty()) {
        const bool ours =
            bytes.size() >= kHeaderBytes && std::memcmp(bytes.data(), kMagic, sizeof kMagic) == 0;
        std::uint16_t version = 0;
        if (ours) std::memcpy(&version, bytes.data() + 4, sizeof version);
        if (!ours || version != kVersion) {
            // Not an admin log this build can read. Kept rather than
            // overwritten: it is somebody's record of something.
            const std::string aside = path + ".unreadable";
            if (std::rename(path.c_str(), aside.c_str()) != 0) {
                noteOut = path + ": not an admin log, and it cannot be moved aside; admin "
                                 "commands are logged in memory only";
                return false;
            }
            noteOut = path + ": not an admin log (moved to " + aside + "); starting a new one";
            bytes.clear();
        } else {
            good = kHeaderBytes;
            while (bytes.size() - good >= 4) {
                std::uint32_t length = 0;
                std::memcpy(&length, bytes.data() + good, sizeof length);
                if (length > kMaxBodyBytes || bytes.size() - good - 4 < std::size_t(length) + 4) break;
                const std::string body = bytes.substr(good + 4, length);
                std::uint32_t sum = 0;
                std::memcpy(&sum, bytes.data() + good + 4 + length, sizeof sum);
                if (sum != fnv1a(body)) break;
                ByteReader r(reinterpret_cast<const std::byte*>(body.data()), body.size());
                AdminLogEntry entry;
                entry.atMillis = r.i64();
                entry.tier = r.i8();
                entry.username = r.str();
                entry.lentBy = r.str();
                entry.command = r.str();
                if (!r.ok()) break;
                keep(std::move(entry));
                good += 4 + std::size_t(length) + 4;
            }
            if (good < bytes.size()) {
                noteOut = path + ": cut " + std::to_string(bytes.size() - good) +
                          " damaged byte(s) off the end, after " + std::to_string(entries_.size()) +
                          " whole record(s)";
            }
        }
    }

    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd_ < 0) {
        noteOut = path + ": cannot be opened for writing; admin commands are logged in memory only";
        return false;
    }
    if (good == 0) {
        // New, or set aside above: begin it with its header.
        if (::ftruncate(fd_, 0) != 0) {
            close();
            noteOut = path + ": cannot be started; admin commands are logged in memory only";
            return false;
        }
        length_ = 0;
        if (!durable::appendWhole(fd_, length_, header())) {
            close();
            noteOut = path + ": cannot be written; admin commands are logged in memory only";
            return false;
        }
    } else {
        if (good < bytes.size() && ::ftruncate(fd_, static_cast<off_t>(good)) != 0) {
            close();
            noteOut = path + ": its damaged end cannot be cut off; admin commands are logged "
                             "in memory only";
            return false;
        }
        length_ = good;
    }
    return true;
}

// Close the admin log.
// Time O(1), space O(1).
void AdminLog::close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    length_ = 0;
}

// Append the admin log.
// Time O(entries + bytes^2), space O(bytes).
bool AdminLog::append(AdminLogEntry entry) {
    entry.command = capped(entry.command, kMaxCommandBytes);
    const std::string record = encodeRecord(entry);
    keep(std::move(entry));
    if (fd_ < 0) return false;
    if (!durable::appendWhole(fd_, length_, record)) return false;
    // To the disk without waiting on it: a command is rare, and the tick
    // has better things to do. The previous ticket is read once, which is
    // what lets Node forget it.
    if (syncTicket_ != 0) durable::syncState(syncTicket_);
    syncTicket_ = durable::beginSync(path_);
    return true;
}

} // namespace flix
