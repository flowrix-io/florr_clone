#pragma once
// The admin log: every `/admin` command run on this server, who ran it, at
// what standing and when, kept in a binary file beside the database.
//
// Before this the one trace of a console command was the echo on the admin's
// own chat and, for the commands that `audit()` them, a line in the server's
// stdout -- which a restart with the log going nowhere loses. This is the
// record `/admin history` shows.
//
// The file, `admin_log.bin` beside the database (gitignored), little-endian:
//
//   file   := header record*
//   header := "FXAL" u16 version u16 0
//   record := u32 length, body[length], u32 fnv1a32(body)
//   body   := i64 atMillis, i8 tier, str username, str lentBy, str command
//
// `str` is ByteWriter's: a u16 length, then that many bytes. A record is only
// appended, whole, by one write (durable::appendWhole cuts a short one back
// off), so the only damage a crash can leave is a torn last record; open()
// finds the last record whose length and checksum hold and cuts the file back
// to it, so the next append follows a valid one.
//
// The command is stored as the echo shows it (adminCommandForLog): the
// database editor's key and a cluster key are blanked before they are
// written, as they are before they reach chat.
//
// A shard holds none: the gateway it forwards for writes the line, once, for
// the whole cluster (GameServer::gwRouteChat).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>

namespace flix {

struct AdminLogEntry {
    /// Wall clock, Unix milliseconds (Database::nowMillis).
    std::int64_t atMillis = 0;
    /// adminTier() when it ran: kOwnerAdminTier, 1-4.
    int tier = 0;
    /// The account that ran it, by its username.
    std::string username;
    /// For a console lent by `grant_admin`, who lent it; empty for an
    /// account with the database flag.
    std::string lentBy;
    /// The command after `/admin `, with any secret blanked.
    std::string command;
};

/// `command` (the text after `/admin `) as it may be shown and stored: the
/// database editor's key and a cluster key are replaced with `****`.
/// Get the admin command for log.
/// Time O(words * bytes + bytes^2), space O(bytes).
std::string adminCommandForLog(const std::string& command);

class AdminLog {
  public:
    static constexpr const char* kFileName = "admin_log.bin";
    static constexpr std::uint16_t kVersion = 1;
    /// The newest this many are held in memory, which is what the menu
    /// browses. The file keeps every record.
    static constexpr std::size_t kKeptInMemory = 20000;
    /// A command longer than this is cut, at a UTF-8 boundary. Far over any
    /// chat line, which is where a command comes from.
    static constexpr std::size_t kMaxCommandBytes = 2048;

    // Initialize the admin log.
    // Time O(1), space O(1).
    AdminLog() = default;
    // Release resources held by the admin log.
    // Time O(1), space O(1).
    ~AdminLog();
    AdminLog(const AdminLog&) = delete;
    AdminLog& operator=(const AdminLog&) = delete;

    /// `admin_log.bin` in the directory holding `databasePath`.
    /// Find the corresponding file.
    /// Time O(bytes), space O(bytes).
    static std::string fileFor(const std::string& databasePath);

    /// Reads the file at `path`, creating it when it is missing, and keeps
    /// it open for appending. A torn or damaged tail is cut off (`noteOut`
    /// says so); a file that is not an admin log at all is set aside as
    /// `<path>.unreadable` and a new one begun. False only when no file can
    /// be written at `path`, and the log then keeps entries in memory only.
    /// Open the admin log.
    /// Time O(bytes^2 + bytes * entries), space O(bytes).
    bool open(const std::string& path, std::string& noteOut);
    // Close the admin log.
    // Time O(1), space O(1).
    void close();
    // Check whether the admin log is open.
    // Time O(1), space O(1).
    bool isOpen() const { return fd_ >= 0; }
    // Get the path.
    // Time O(1), space O(1).
    const std::string& path() const { return path_; }

    /// Adds `entry` to memory and to the end of the file. False when the
    /// file could not take it (it is still held in memory).
    /// Append the admin log.
    /// Time O(entries + bytes^2), space O(bytes).
    bool append(AdminLogEntry entry);

    /// Oldest first.
    /// Get the entries.
    /// Time O(1), space O(1).
    const std::deque<AdminLogEntry>& entries() const { return entries_; }

    /// The record's bytes, without its length and checksum. Exposed for the
    /// tests, which write damaged files with it.
    /// Encode the body.
    /// Time O(bytes), space O(bytes).
    static std::string encodeBody(const AdminLogEntry&);
    // Encode the record.
    // Time O(bytes), space O(bytes).
    static std::string encodeRecord(const AdminLogEntry&);
    // Get the header.
    // Time O(bytes), space O(bytes).
    static std::string header();

  private:
    // Keep the admin log.
    // Time O(entries), space O(1) (amortized).
    void keep(AdminLogEntry entry);

    std::string path_;
    int fd_ = -1;
    std::uint64_t length_ = 0;
    int syncTicket_ = 0;
    std::deque<AdminLogEntry> entries_;
};

} // namespace flix
