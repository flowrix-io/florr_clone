// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "shared/net/transport.h"
#include "shared/net/protocol.h"
#include "shared/net/websocket.h"

#include <cerrno>
#include <cstring>

#ifndef __EMSCRIPTEN__
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>

namespace flix::net {

namespace {

constexpr std::size_t kFrameHeaderBytes = 4;
/// Read chunk. Big enough that a burst of client input arrives in one call,
/// small enough that an idle connection is not holding a page per socket.
constexpr std::size_t kReadChunk = 16 * 1024;
/// Once this many consumed bytes pile up at the front of the inbound buffer,
/// compact it. Erasing after every frame would memmove the remainder each
/// time; waiting forever would grow the buffer without bound.
constexpr std::size_t kCompactThreshold = 64 * 1024;
/// How long a connection marked for close may take to drain what is queued
/// for it. Long enough for any reader at all to take a refusal or a
/// SessionReplaced; a peer still holding bytes after this has stopped reading,
/// and would otherwise keep the connection open for as long as it liked.
constexpr double kCloseDrainMillis = 10000.0;
/// How long an accepted socket, or a dialled link, has to finish saying what
/// it is -- its first bytes, or the WebSocket handshake -- before it is let go.
constexpr double kHandshakeMillis = 15000.0;
/// The most of the byte stream one WebSocket frame carries.
constexpr std::size_t kWireChunk = 64 * 1024;

/// The clock arrivals are stamped on. Only ever compared with itself.
/// Read the monotonic clock in milliseconds.
/// Time O(1), space O(1).
double steadyMillis() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

#ifndef __EMSCRIPTEN__
// Set the non blocking.
// Time O(1), space O(1).
bool setNonBlocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

// Set the no delay.
// Time O(1), space O(1).
void setNoDelay(int fd) {
    // Snapshots are small and latency-critical; Nagle would hold a partial
    // one back waiting for company it will not get.
    int on = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
}

// Describe the peer.
// Time O(bytes), space O(bytes).
std::string describePeer(const sockaddr_storage& addr) {
    char host[INET6_ADDRSTRLEN] = {0};
    std::uint16_t port = 0;
    if (addr.ss_family == AF_INET) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(&addr);
        ::inet_ntop(AF_INET, &v4->sin_addr, host, sizeof host);
        port = ntohs(v4->sin_port);
    } else if (addr.ss_family == AF_INET6) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&addr);
        ::inet_ntop(AF_INET6, &v6->sin6_addr, host, sizeof host);
        port = ntohs(v6->sin6_port);
    }
    return std::string(host) + ":" + std::to_string(port);
}

// Check the would block.
// Time O(1), space O(1).
bool wouldBlock() {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}
#else
/// How far ahead of the transport this side will run before it stops feeding a
/// channel. A socket says "not now" with EAGAIN; a WebSocket or a QUIC stream
/// says it by holding bytes, so the stop has to be a number. One read chunk is
/// enough to keep the wire busy without handing an unbounded queue to a peer
/// that has stopped reading -- the connection's own backlog cap is what
/// finally drops it.
constexpr std::size_t kWebSendHighWater = 256 * 1024;
#endif

} // namespace

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

// Initialize the connection.
// Time O(1), space O(1).
Connection::Connection(int fd, ConnectionId id, std::string peer)
    : fd_(fd), id_(id), peer_(std::move(peer)) {
}

// Release resources held by the connection.
// Time O(1), space O(1).
Connection::~Connection() {
    shutdownNow();
}

// Shutdown the now.
// Time O(1), space O(1).
void Connection::shutdownNow() {
    sink_ = nullptr;
    if (fd_ < 0) return;
#ifdef __EMSCRIPTEN__
    web::close(fd_);
#else
    ::close(fd_);
#endif
    fd_ = -1;
}

// Close the gracefully.
// Time O(1), space O(1).
void Connection::closeGracefully() {
    if (closing_) return;
    closing_ = true;
    closingSinceMillis_ = steadyMillis();
}

// Check the wants write.
// Time O(1), space O(1).
bool Connection::wantsWrite() const {
    if (wireOutSent_ < wireOut_.size()) return true;
    // Framing queued during a handshake waits for the WebSocket to open.
    return ready() && outboundSent_ < outbound_.size();
}

// Check whether the connection is ready.
// Time O(1), space O(1).
bool Connection::ready() const {
    return wire_ == Wire::Raw || wire_ == Wire::WebSocket;
}

// Start the client handshake.
// Time O(items * bytes), space O(bytes) (amortized).
void Connection::beginClientHandshake(const std::string& path) {
    wsClient_ = true;
    wsKey_ = ws::newKey();
    wire_ = Wire::ClientHandshake;
    const std::string request = ws::request(peer_, path, wsKey_);
    const auto* bytes = reinterpret_cast<const std::byte*>(request.data());
    wireOut_.insert(wireOut_.end(), bytes, bytes + request.size());
}

// Unpack the message.
// Time O(bytes + frames), space O(bytes) (per batch).
bool Connection::unwrap(std::string& errorOut) {
    // Store the next value.
    // Callback time O(items), space O(1) (amortized).
    const auto put = [this](const std::string& text) {
        const auto* bytes = reinterpret_cast<const std::byte*>(text.data());
        wireOut_.insert(wireOut_.end(), bytes, bytes + text.size());
    };
    // Convert the character to lowercase.
    // Callback time O(bytes), space O(1).
    const auto lower = [](std::string s) {
        for (char& c : s)
            c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        return s;
    };
    for (;;) {
        switch (wire_) {
            case Wire::Raw:
                return true;
            case Wire::Sniffing: {
                // An HTTP upgrade starts with GET; the transport's own framing
                // starts with a little-endian length, which never spells it.
                static const char kGet[] = "GET ";
                const std::size_t n = std::min<std::size_t>(wireIn_.size(), 4);
                if (n == 0) return true;
                if (std::memcmp(wireIn_.data(), kGet, n) != 0) {
                    wire_ = Wire::Raw;
                    inbound_.insert(inbound_.end(), wireIn_.begin(), wireIn_.end());
                    noteArrival(wireIn_.size(), steadyMillis());
                    wireIn_.clear();
                    return true;
                }
                if (n < 4) return true;
                wire_ = Wire::ServerHandshake;
                continue;
            }
            case Wire::ServerHandshake:
            case Wire::ClientHandshake: {
                const std::size_t end = ws::headEnd(wireIn_.data(), wireIn_.size());
                if (end == 0) {
                    if (wireIn_.size() <= ws::kMaxHeadBytes) return true;
                    errorOut = "websocket handshake too long";
                    return false;
                }
                const std::string text(reinterpret_cast<const char*>(wireIn_.data()), end);
                wireIn_.erase(wireIn_.begin(), wireIn_.begin() + static_cast<std::ptrdiff_t>(end));
                ws::Head head;
                const bool parsed = ws::parseHead(text, head);
                if (wire_ == Wire::ClientHandshake) {
                    if (!parsed || head.first.rfind("HTTP/1.1 101", 0) != 0 ||
                        head.header("sec-websocket-accept") != ws::acceptFor(wsKey_)) {
                        errorOut =
                            "websocket refused: " + (parsed ? head.first : std::string("no answer"));
                        return false;
                    }
                    wire_ = Wire::WebSocket;
                    continue;
                }
                // "GET <path> HTTP/1.1"
                const std::size_t space = head.first.find(' ');
                const std::size_t space2 =
                    space == std::string::npos ? space : head.first.find(' ', space + 1);
                const std::string key = head.header("sec-websocket-key");
                if (!parsed || space == std::string::npos || space2 == std::string::npos ||
                    head.first.compare(0, space, "GET") != 0 ||
                    lower(head.header("upgrade")) != "websocket" ||
                    head.header("sec-websocket-version") != "13" || key.empty()) {
                    put(ws::badRequest());
                    wireIn_.clear();
                    closeGracefully();
                    return true;
                }
                std::string target = head.first.substr(space + 1, space2 - space - 1);
                target = target.substr(0, target.find('?'));
                path_ = target.substr(0, 200);
                // Verbatim, and believed by nobody here, as the web backend keeps
                // them: see clientAddress (server/account_limits.h).
                std::string hops = head.header("x-forwarded-for");
                if (hops.size() > 400) hops = hops.substr(hops.size() - 400);
                forwarded_.forwardedFor = hops;
                forwarded_.realIp = head.header("x-real-ip").substr(0, 200);
                forwarded_.cfConnectingIp = head.header("cf-connecting-ip").substr(0, 200);
                put(ws::switching(key));
                wire_ = Wire::WebSocket;
                continue;
            }
            case Wire::WebSocket: {
                std::size_t at = 0;
                bool ok = true;
                while (at < wireIn_.size()) {
                    ws::Frame frame;
                    std::size_t used = 0;
                    const ws::Decoded got = ws::decode(wireIn_.data() + at, wireIn_.size() - at,
                                                       !wsClient_, frame, used, errorOut);
                    if (got == ws::Decoded::NeedMore) break;
                    if (got == ws::Decoded::Error) {
                        ok = false;
                        break;
                    }
                    at += used;
                    if (frame.opcode <= 0x2) {
                        // Text, binary and continuation alike: the stream's own
                        // length prefixes are what find its frames.
                        if (!frame.payload.empty()) {
                            inbound_.insert(inbound_.end(), frame.payload.begin(), frame.payload.end());
                            noteArrival(frame.payload.size(), steadyMillis());
                        }
                    } else if (frame.opcode == 0x8) {
                        ws::encode(wireOut_, 0x8, frame.payload.data(),
                                   std::min<std::size_t>(frame.payload.size(), 2), wsClient_);
                        errorOut = "peer closed";
                        ok = false;
                        break;
                    } else if (frame.opcode == 0x9) {
                        ws::encode(wireOut_, 0xA, frame.payload.data(), frame.payload.size(),
                                   wsClient_);
                    } else if (frame.opcode != 0xA) {
                        errorOut = "websocket opcode unknown";
                        ok = false;
                        break;
                    }
                }
                wireIn_.erase(wireIn_.begin(), wireIn_.begin() + static_cast<std::ptrdiff_t>(at));
                return ok;
            }
        }
        return true;
    }
}

// Wrap the connection.
// Time O(bytes + frames), space O(bytes) (per batch).
void Connection::wrap() {
    if (wire_ != Wire::WebSocket) return;
    while (outboundSent_ < outbound_.size()) {
        const std::size_t chunk = std::min(outbound_.size() - outboundSent_, kWireChunk);
        ws::encode(wireOut_, 0x2, outbound_.data() + outboundSent_, chunk, wsClient_);
        outboundSent_ += chunk;
        streamWritten_ += chunk;
    }
    compactOutbound();
}

// Discard the inbound.
// Time O(items), space O(1).
void Connection::discardInbound() {
    wireIn_.clear();
    inbound_.clear();
    inboundConsumed_ = 0;
    arrivals_.clear();
    streamFramed_ = streamRead_;
}

// Mark the failed.
// Time O(bytes + items), space O(bytes).
void Connection::markFailed(const std::string& reason) {
    failure_ = reason.empty() ? "write failed" : reason;
    // Nothing queued can reach a dead socket, and nothing queued from here on
    // should be held for one: closing_ makes send() discard, the same as it
    // does for a connection that is on its way out for any other reason.
    outbound_.clear();
    outboundSent_ = 0;
    closing_ = true;
}

// Send the message.
// Time O(bytes + frames), space O(bytes) (per batch).
void Connection::send(const std::byte* data, std::size_t size) {
    if (!open() || closing_) return;
    const std::uint32_t length = static_cast<std::uint32_t>(size);
    const std::size_t at = outbound_.size();
    outbound_.resize(at + kFrameHeaderBytes + size);
    std::memcpy(outbound_.data() + at, &length, sizeof length);
    if (size) std::memcpy(outbound_.data() + at + kFrameHeaderBytes, data, size);
}

// Drain to sink.
// Time O(bytes + T), space O(S).
void Connection::drainToSink() {
    // Taken out first: the sink hands the frame on to another connection, and
    // nothing it does may find these bytes still queued.
    std::vector<std::byte> queued;
    queued.swap(outbound_);
    outboundSent_ = 0;
    std::size_t at = 0;
    while (at + kFrameHeaderBytes <= queued.size()) {
        std::uint32_t length = 0;
        std::memcpy(&length, queued.data() + at, sizeof length);
        at += kFrameHeaderBytes;
        sink_(queued.data() + at, length);
        at += length;
    }
    streamWritten_ += queued.size();
}

// Send the message.
// Time O(bytes + frames), space O(bytes) (per batch).
void Connection::send(const ByteWriter& message) {
    send(message.data(), message.size());
}

#ifdef __EMSCRIPTEN__

// Read the available.
// Time O(bytes + frames), space O(bytes) (per batch).
bool Connection::readAvailable(std::string& errorOut) {
    // Read into a scratch buffer and appended, rather than read into a
    // resized inbound_: resizing zero-fills the whole chunk, and the server
    // reads every connection each time anything arrives on any of them
    // (flix_server_wake), so that would be 16 KB cleared per connection per
    // arrival, nearly all of it to find nothing waiting. One buffer will do:
    // this never re-enters.
    static std::byte scratch[kReadChunk];
    while (true) {
        double ageMillis = 0;
        const int n = web::recv(fd_, scratch, static_cast<int>(kReadChunk), ageMillis);
        if (n > 0) {
            inbound_.insert(inbound_.end(), scratch, scratch + n);
            noteArrival(static_cast<std::size_t>(n), steadyMillis() - ageMillis);
            // Not the end even when short: a read stops at the end of each
            // delivery, so only an empty one says the queue is drained.
            continue;
        }
        if (n == 0) return true; // nothing waiting, which is not an end
        const std::string reason = web::error(fd_);
        errorOut = reason.empty() ? "peer closed" : reason;
        return false;
    }
}

// Write the available.
// Time O(bytes + frames), space O(bytes) (per batch).
bool Connection::writeAvailable(std::string& errorOut) {
    while (outboundSent_ < outbound_.size()) {
        // The transport's own queue is the EAGAIN here: past the high water
        // mark this side stops feeding it and the rest waits for the next
        // pass, which is what keeps a slow peer's backlog on this object --
        // where maxPendingBytes can see and cap it -- rather than inside a
        // JavaScript object that grows without anybody counting.
        if (web::buffered(fd_) >= kWebSendHighWater) break;
        const std::size_t remaining = outbound_.size() - outboundSent_;
        const std::size_t chunk = std::min(remaining, kReadChunk);
        if (!web::send(fd_, outbound_.data() + outboundSent_, static_cast<int>(chunk))) {
            const std::string reason = web::error(fd_);
            errorOut = reason.empty() ? "send failed" : reason;
            return false;
        }
        outboundSent_ += chunk;
        streamWritten_ += chunk;
    }
    compactOutbound();
    return true;
}

// Get the transport buffered.
// Time O(1), space O(1).
std::size_t Connection::transportBuffered() const {
    return fd_ >= 0 ? web::buffered(fd_) : 0;
}

#else

// Read the available.
// Time O(bytes + frames), space O(bytes) (per batch).
bool Connection::readAvailable(std::string& errorOut) {
    // Plain framing straight in; anything else is unwrapped first.
    const bool raw = wire_ == Wire::Raw;
    std::vector<std::byte>& into = raw ? inbound_ : wireIn_;
    bool alive = true;
    while (true) {
        const std::size_t at = into.size();
        into.resize(at + kReadChunk);
        const ssize_t n = ::recv(fd_, into.data() + at, kReadChunk, 0);
        if (n > 0) {
            into.resize(at + static_cast<std::size_t>(n));
            if (raw) noteArrival(static_cast<std::size_t>(n), steadyMillis());
            // A short read means the socket is drained; going round again
            // would only earn an EAGAIN.
            if (static_cast<std::size_t>(n) < kReadChunk) break;
            continue;
        }
        into.resize(at);
        if (n == 0) {
            errorOut = "peer closed";
            alive = false;
            break;
        }
        if (wouldBlock()) break;
        errorOut = std::strerror(errno);
        alive = false;
        break;
    }
    // What arrived ahead of a close is still delivered.
    if (!raw && !unwrap(errorOut)) return false;
    return alive;
}

// Write the wire.
// Time O(bytes + frames), space O(bytes) (per batch).
bool Connection::writeWire(std::string& errorOut) {
    while (wireOutSent_ < wireOut_.size()) {
        const ssize_t n = ::send(fd_, wireOut_.data() + wireOutSent_, wireOut_.size() - wireOutSent_,
#ifdef MSG_NOSIGNAL
                                 MSG_NOSIGNAL
#else
                                 0
#endif
        );
        if (n > 0) {
            wireOutSent_ += static_cast<std::size_t>(n);
            continue;
        }
        if (wouldBlock()) break;
        errorOut = std::strerror(errno);
        return false;
    }
    if (wireOutSent_ == wireOut_.size()) {
        wireOut_.clear();
        wireOutSent_ = 0;
    } else if (wireOutSent_ > kCompactThreshold) {
        wireOut_.erase(wireOut_.begin(), wireOut_.begin() + static_cast<std::ptrdiff_t>(wireOutSent_));
        wireOutSent_ = 0;
    }
    return true;
}

// Write the available.
// Time O(bytes + frames), space O(bytes) (per batch).
bool Connection::writeAvailable(std::string& errorOut) {
    if (wire_ != Wire::Raw) {
        wrap();
        return writeWire(errorOut);
    }
    while (outboundSent_ < outbound_.size()) {
        const std::size_t remaining = outbound_.size() - outboundSent_;
        const ssize_t n = ::send(fd_, outbound_.data() + outboundSent_, remaining,
#ifdef MSG_NOSIGNAL
                                 MSG_NOSIGNAL
#else
                                 0
#endif
        );
        if (n > 0) {
            outboundSent_ += static_cast<std::size_t>(n);
            streamWritten_ += static_cast<std::uint64_t>(n);
            continue;
        }
        if (wouldBlock()) break;
        errorOut = std::strerror(errno);
        return false;
    }

    compactOutbound();
    return true;
}

/// What is wrapped for a WebSocket and not yet taken by the kernel: the
/// backlog cap counts it, as the web backend's counts what Node holds.
/// Get the transport buffered.
/// Time O(1), space O(1).
std::size_t Connection::transportBuffered() const {
    return wireOut_.size() - wireOutSent_;
}

#endif // __EMSCRIPTEN__

// Note the arrival.
// Time O(1), space O(1) (amortized).
void Connection::noteArrival(std::size_t bytes, double atMillis) {
    streamRead_ += bytes;
    arrivals_.push_back(Arrival{streamRead_, atMillis});
}

// Get the frame age time in milliseconds.
// Time O(1), space O(1).
double Connection::frameAgeMillis() const {
    return std::max(0.0, steadyMillis() - frameArrivedMillis_);
}

// Update the compact outbound.
// Time O(items), space O(1).
void Connection::compactOutbound() {
    if (outboundSent_ == outbound_.size()) {
        outbound_.clear();
        outboundSent_ = 0;
    } else if (outboundSent_ > kCompactThreshold) {
        outbound_.erase(outbound_.begin(),
                        outbound_.begin() + static_cast<std::ptrdiff_t>(outboundSent_));
        outboundSent_ = 0;
    }
}

// Get next frame.
// Time O(bytes + frames), space O(bytes) (per batch).
bool Connection::nextFrame(std::vector<std::byte>& out) {
    const std::size_t available = inbound_.size() - inboundConsumed_;
    if (available < kFrameHeaderBytes) return false;

    std::uint32_t length = 0;
    std::memcpy(&length, inbound_.data() + inboundConsumed_, sizeof length);
    if (length > maxFrameBytes) {
        // Refuse before allocating: a corrupt or hostile prefix must cost a
        // dropped connection, not a gigabyte. Failed rather than closed
        // gracefully: a graceful close waits for the outbound queue, and
        // while it waited every read appended to a buffer this prefix would
        // never let drain.
        markFailed("frame of " + std::to_string(length) + " bytes refused");
        return false;
    }
    if (available < kFrameHeaderBytes + length) return false;

    const std::byte* body = inbound_.data() + inboundConsumed_ + kFrameHeaderBytes;
    out.assign(body, body + length);
    inboundConsumed_ += kFrameHeaderBytes + length;

    // The frame arrived with the read holding its last byte. A read it ends
    // exactly is done with; one it ends inside also starts the next frame.
    streamFramed_ += kFrameHeaderBytes + length;
    while (!arrivals_.empty() && arrivals_.front().streamEnd < streamFramed_) {
        arrivals_.pop_front();
    }
    if (!arrivals_.empty()) {
        frameArrivedMillis_ = arrivals_.front().atMillis;
        if (arrivals_.front().streamEnd == streamFramed_) arrivals_.pop_front();
    }

    if (inboundConsumed_ == inbound_.size()) {
        inbound_.clear();
        inboundConsumed_ = 0;
    } else if (inboundConsumed_ > kCompactThreshold) {
        inbound_.erase(inbound_.begin(),
                       inbound_.begin() + static_cast<std::ptrdiff_t>(inboundConsumed_));
        inboundConsumed_ = 0;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Listener
// ---------------------------------------------------------------------------

// Initialize the listener.
// Time O(1), space O(1).
Listener::Listener() = default;
// Release resources held by the listener.
// Time O(connections), space O(1).
Listener::~Listener() {
    stop();
}

#ifdef __EMSCRIPTEN__

// Start the listener.
// Time O(bytes), space O(bytes).
bool Listener::start(std::uint16_t port, std::string& errorOut) {
    stop();
    listenFd_ = web::listen(port, bindHost, certPath, keyPath, webRoot);
    if (listenFd_ < 0) {
        // Node binds a real port; a page keeps an in-page listener per port
        // for connections made from the same page. Either way one port is
        // one listener, so this is the bind() failure of the web backend.
        errorOut = "port " + std::to_string(port) + " is already listened on in this runtime";
        return false;
    }
    return true;
}

// Stop the listener.
// Time O(1), space O(1).
void Listener::stop() {
    connections_.clear();
    if (listenFd_ >= 0) {
        web::close(listenFd_);
        listenFd_ = -1;
    }
}

// Accept the pending.
// Time O(pending + T), space O(pending + S) (including connection callbacks).
void Listener::acceptPending(TransportHandler& handler) {
    while (true) {
        const int channel = web::accept(listenFd_);
        if (channel < 0) break;
        auto connection = std::make_unique<Connection>(channel, nextId_++, web::peer(channel));
        connection->forwarded_ = web::forwarded(channel);
        connection->path_ = web::path(channel);
        connection->maxFrameBytes = maxFrameBytes;
        // The page or Node finished whatever handshake there was.
        connection->announced_ = true;
        Connection& ref = *connection;
        connections_.push_back(std::move(connection));
        handler.onConnect(ref);
    }
}

#else

// Start the listener.
// Time O(bytes + connections), space O(bytes).
bool Listener::start(std::uint16_t port, std::string& errorOut) {
    stop();

    listenFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) {
        errorOut = std::strerror(errno);
        return false;
    }

    int on = 1;
    ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    if (bindHost.empty()) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, bindHost.c_str(), &addr.sin_addr) != 1) {
        errorOut = "invalid IPv4 bind address: " + bindHost;
        stop();
        return false;
    }
    addr.sin_port = htons(port);

    if (::bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        errorOut = "bind: " + std::string(std::strerror(errno));
        stop();
        return false;
    }
    if (::listen(listenFd_, 128) != 0) {
        errorOut = "listen: " + std::string(std::strerror(errno));
        stop();
        return false;
    }
    if (!setNonBlocking(listenFd_)) {
        errorOut = "fcntl: " + std::string(std::strerror(errno));
        stop();
        return false;
    }

    return true;
}

// Stop the listener.
// Time O(connections), space O(1).
void Listener::stop() {
    connections_.clear();
    if (listenFd_ >= 0) {
        ::close(listenFd_);
        listenFd_ = -1;
    }
}

// Accept the pending.
// Time O(pending + T), space O(pending + S) (including connection callbacks).
void Listener::acceptPending(TransportHandler& handler) {
    while (true) {
        sockaddr_storage addr{};
        socklen_t addrLen = sizeof addr;
        const int fd = ::accept(listenFd_, reinterpret_cast<sockaddr*>(&addr), &addrLen);
        if (fd < 0) {
            // EMFILE means the process is out of descriptors. Stopping the
            // accept loop leaves the pending connection queued rather than
            // spinning on the same error for the rest of the tick.
            break;
        }
        if (!setNonBlocking(fd)) {
            ::close(fd);
            continue;
        }
        setNoDelay(fd);

        auto connection = std::make_unique<Connection>(fd, nextId_++, describePeer(addr));
        connection->maxFrameBytes = maxFrameBytes;
        connection->acceptedMillis_ = steadyMillis();
        if (webSockets) {
            // Plain framing or a WebSocket: its first bytes say, and it is
            // announced once they have (service()), with its path if any.
            connection->wire_ = Connection::Wire::Sniffing;
            connections_.push_back(std::move(connection));
            continue;
        }
        connection->announced_ = true;
        Connection& ref = *connection;
        connections_.push_back(std::move(connection));
        handler.onConnect(ref);
    }
}

#endif // __EMSCRIPTEN__

// Get the late error.
// Time O(1), space O(1).
std::string Listener::lateError() const {
    return listenFd_ >= 0 && web::state(listenFd_) == web::State::Closed ? web::error(listenFd_)
                                                                         : std::string();
}

// Register a connection managed outside the listener.
// Time O(connections), space O(1) (amortized).
Connection& Listener::adopt(ConnectionId id, std::string peer,
                            std::function<void(const std::byte*, std::size_t)> sink) {
    abandon(id);
    auto connection = std::make_unique<Connection>(-1, id, std::move(peer));
    connection->sink_ = std::move(sink);
    // Announced to nobody, but its close is reported like any other's.
    connection->announced_ = true;
    Connection& ref = *connection;
    connections_.push_back(std::move(connection));
    return ref;
}

// Abandon the listener.
// Time O(connections), space O(1).
void Listener::abandon(ConnectionId id) {
    for (auto& c : connections_) {
        if (c->id() == id && c->adopted()) c->shutdownNow();
    }
    sweepClosed();
}

// Hand the connection back to its caller.
// Time O(connections), space O(1).
std::unique_ptr<Connection> Listener::release(ConnectionId id) {
    for (auto it = connections_.begin(); it != connections_.end(); ++it) {
        if ((*it)->id() != id || (*it)->adopted()) continue;
        std::unique_ptr<Connection> out = std::move(*it);
        connections_.erase(it);
        return out;
    }
    return nullptr;
}

// Get the take.
// Time O(1), space O(1) (amortized).
Connection& Listener::take(std::unique_ptr<Connection> connection) {
    connection->id_ = nextId_++;
    connection->announced_ = true;
    Connection& ref = *connection;
    connections_.push_back(std::move(connection));
    return ref;
}

// Sweep the closed.
// Time O(connections), space O(1).
void Listener::sweepClosed() {
    connections_.erase(std::remove_if(connections_.begin(), connections_.end(),
                                      // Choose which connections to remove.
                                      // Callback time O(1), space O(1).
                                      [](const std::unique_ptr<Connection>& c) { return !c->open(); }),
                       connections_.end());
}

// Poll the adopted.
// Time O(connections + bytes + T), space O(connections + buffers + S) (including callbacks).
void Listener::pollAdopted(TransportHandler& handler) {
    bool any = false;
    for (std::size_t i = 0; i < connections_.size(); ++i) {
        Connection& c = *connections_[i];
        if (!c.adopted()) continue;
        any = true;
        if (c.wantsWrite()) {
            if (beforeWrite) beforeWrite();
            c.drainToSink();
        }
        if (c.closing()) drop(c, handler, "closed by server");
    }
    if (any) sweepClosed();
}

// Find the matching entry in the listener.
// Time O(connections), space O(1).
Connection* Listener::find(ConnectionId id) {
    for (auto& c : connections_) {
        if (c->id() == id) return c.get();
    }
    return nullptr;
}

// Visit each entry.
// Time O(connections + T), space O(S) (including callbacks).
void Listener::each(const std::function<void(Connection&)>& fn) {
    // Index rather than iterate: a callback may queue a close, and while that
    // does not remove entries here, keeping this index-based makes it safe if
    // it ever does.
    for (std::size_t i = 0; i < connections_.size(); ++i)
        fn(*connections_[i]);
}

// Close the listener.
// Time O(connections), space O(1).
void Listener::close(ConnectionId id) {
    if (Connection* c = find(id)) c->closeGracefully();
}

// Drop the listener.
// Time O(T), space O(S) (including onDisconnect()).
void Listener::drop(Connection& c, TransportHandler& handler, const std::string& reason) {
    // One the handler never heard of is not its to hear the end of.
    if (c.announced_) handler.onDisconnect(c, reason);
    c.shutdownNow();
}

// Drop the failed.
// Time O(connections + T), space O(S) (including drop()).
void Listener::dropFailed(TransportHandler& handler) {
    // Index rather than iterate, as in each(): onDisconnect is the owner's
    // code, and nothing about this loop should depend on what it does.
    for (std::size_t i = 0; i < connections_.size(); ++i) {
        Connection& c = *connections_[i];
        if (c.open() && c.failed()) drop(c, handler, c.failure_);
    }
}

// Process the listener.
// Time O(bytes + frames + T), space O(bytes + S) (including message dispatch).
bool Listener::service(Connection& c, bool readable, bool writable, TransportHandler& handler,
                       int& delivered, std::string& error) {
    if (writable && c.wantsWrite() && beforeWrite) beforeWrite();
    if (writable && !c.writeAvailable(error)) return false;

    if (readable) {
        const bool alive = c.readAvailable(error);
        if (!c.announced_ && c.ready() && !c.closing()) {
            c.announced_ = true;
            handler.onConnect(c);
            if (!c.open()) return false;
        }
        // A connection the server is done with is not listened to while its
        // last bytes drain: a replaced session, a refused handshake. What it
        // sends is discarded unread -- acting on it would let a socket go on
        // talking after its close, and keeping it would let one that never
        // drains buffer without limit.
        if (c.closing()) c.discardInbound();
        while (c.nextFrame(frameScratch_)) {
            ByteReader reader(frameScratch_.data(), frameScratch_.size());
            handler.onMessage(c, reader);
            ++delivered;
            // A handler may have closed this connection out from under us.
            if (!c.open()) return false;
            if (c.closing()) {
                c.discardInbound();
                break;
            }
        }
        if (!alive) return false;
    }

    if (c.failed()) {
        error = c.failure_;
        return false;
    }
    if (!c.announced_ && !c.closing() && steadyMillis() - c.acceptedMillis_ > kHandshakeMillis) {
        error = "said nothing";
        return false;
    }
    // Counted with what the transport is still holding: on the web backend
    // most of a slow peer's backlog lives there, and a cap that only saw this
    // object's half would never fire.
    if (c.pendingBytes() + c.transportBuffered() >
        (c.maxPendingBytes != 0 ? c.maxPendingBytes : maxPendingBytes)) {
        error = "outbound backlog exceeded";
        return false;
    }
    if (c.closing() && !c.wantsWrite()) {
        error = "closed by server";
        return false;
    }
    if (c.closing() && steadyMillis() - c.closingSinceMillis_ > kCloseDrainMillis) {
        error = "close timed out";
        return false;
    }
    return true;
}

#ifdef __EMSCRIPTEN__

// Process pending network events.
// Time O(connections + bytes + T), space O(connections + buffers + S) (including callbacks).
int Listener::poll(TransportHandler& handler, int timeoutMillis) {
    pollAdopted(handler);
    // A listener that was never started may still hold connections it took.
    if (listenFd_ < 0 && connections_.empty()) return 0;
    // The timeout is deliberately ignored. Bytes reach a channel from the
    // JavaScript event loop, which only runs when this stack has returned to
    // it, so sleeping here would not wait for data -- it would prevent it.
    (void)timeoutMillis;

    // Before anything is serviced: see Listener::flush.
    dropFailed(handler);
    if (listenFd_ >= 0) acceptPending(handler);

    int delivered = 0;
    for (std::size_t i = 0; i < connections_.size(); ++i) {
        Connection& c = *connections_[i];
        if (!c.open() || c.adopted()) continue;
        std::string error;
        // Both directions every pass: a channel has no readiness to report,
        // only a queue that is empty or is not, and both calls handle empty.
        if (!service(c, true, true, handler, delivered, error)) {
            drop(c, handler, error.empty() ? "disconnected" : error);
        }
    }

    sweepClosed();

    return delivered;
}

#else

// Process pending network events.
// Time O(connections + bytes + T), space O(connections + buffers + S) (including callbacks).
int Listener::poll(TransportHandler& handler, int timeoutMillis) {
    pollAdopted(handler);
    // A listener that was never started may still hold connections it took.
    if (listenFd_ < 0 && connections_.empty()) return 0;

    // Before the poll set is built: see Listener::flush. A failed connection
    // has nothing to wait for, and this is also what keeps a socket that is
    // already dead from sitting in the set while poll() sleeps on the rest.
    dropFailed(handler);

    std::vector<pollfd> fds;
    fds.reserve(connections_.size() + 1);
    const std::size_t first = listenFd_ >= 0 ? 1 : 0;
    if (listenFd_ >= 0) fds.push_back(pollfd{listenFd_, POLLIN, 0});
    for (auto& c : connections_) {
        if (!c->open() || c->adopted()) continue;
        short events = POLLIN;
        if (c->wantsWrite()) events |= POLLOUT;
        fds.push_back(pollfd{c->fd(), events, 0});
    }

    const int ready = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), timeoutMillis);
    if (ready < 0 && !wouldBlock()) return 0;

    if (ready > 0 && first == 1 && (fds[0].revents & POLLIN)) acceptPending(handler);

    int delivered = 0;

    // Walk connections by fd so the poll results line up even though
    // acceptPending() may have appended new entries since fds was built.
    std::size_t slot = first;
    for (std::size_t i = 0; i < connections_.size() && slot < fds.size(); ++i) {
        Connection& c = *connections_[i];
        if (!c.open() || c.adopted() || fds[slot].fd != c.fd()) continue;
        const short revents = fds[slot].revents;
        ++slot;
        // A closing connection is serviced with nothing to do, so its drain
        // deadline is checked: a peer that stopped reading raises no event.
        // So is one still saying what it is, whose deadline is checked too.
        if (revents == 0 && !c.closing() && c.announced_) continue;

        std::string error;
        if (!service(c, (revents & (POLLIN | POLLHUP | POLLERR)) != 0, (revents & POLLOUT) != 0,
                     handler, delivered, error)) {
            drop(c, handler, error.empty() ? "disconnected" : error);
        }
    }

    sweepClosed();

    return delivered;
}

#endif // __EMSCRIPTEN__

// Flush the pending data.
// Time O(connections + bytes + T), space O(buffers + S) (including writes).
void Listener::flush() {
    // A write that fails here is NOT the end of the connection's bookkeeping,
    // and closing the socket on the spot is how it once became exactly that.
    // flush() has no handler to tell -- the handler contract is that it hears
    // from poll() -- and a socket closed here was then erased by the next
    // poll()'s sweep of closed connections without ever passing through drop().
    // onDisconnect never ran, so the game server kept the session: signed in,
    // Playing, its flower standing in the world and streamed to everyone near
    // it, with no socket behind it, until that account happened to sign in
    // again or the server restarted. It counted as a player, too, so the
    // server never went idle.
    //
    // It was not a rare path. A client that closes with snapshots it has not
    // read makes the kernel answer with a reset instead of an orderly close,
    // and the first send() after a reset fails. tick() polls and then ends in
    // this flush, so a window closed while the server was mid-tick was seen
    // HERE first whenever that tick had queued it a snapshot -- a few closes in
    // a hundred on a busy server.
    //
    // So the connection is only marked: nothing more is sent to it, and the
    // next poll() hands it to drop() like every other way a connection ends.
    for (auto& c : connections_) {
        if (!c->open() || c->failed() || !c->wantsWrite()) continue;
        if (beforeWrite) beforeWrite();
        if (c->adopted()) {
            c->drainToSink();
            continue;
        }
        std::string error;
        if (!c->writeAvailable(error)) c->markFailed(error);
    }
}

// ---------------------------------------------------------------------------
// Dialer
// ---------------------------------------------------------------------------

// Initialize the dialer.
// Time O(1), space O(1).
Dialer::Dialer() = default;
// Release resources held by the dialer.
// Time O(1), space O(1).
Dialer::~Dialer() {
    disconnect();
}

// Get the WebSocket path.
// Time O(bytes), space O(bytes).
std::string Dialer::wsPath() const {
    return serverLink ? std::string(ws::kLinkPath) : webSocketPath;
}

#ifdef __EMSCRIPTEN__

// Open a network connection.
// Time O(bytes), space O(bytes).
bool Dialer::connect(const std::string& host, std::uint16_t port, std::string& errorOut) {
    disconnect();

    const int channel = web::connect(host, port, wsPath(), secure && !serverLink);
    if (channel < 0) {
        errorOut = "no transport available for " + host + ":" + std::to_string(port);
        state_ = State::Failed;
        error_ = errorOut;
        return false;
    }
    // The peer string is the host:port that was dialled, and it stays that:
    // which transport the channel settles on is decided after this returns,
    // and nothing records it on the Connection.
    connection_ = std::make_unique<Connection>(channel, 1, host + ":" + std::to_string(port));
    connection_->maxFrameBytes = maxFrameBytes;
    state_ = State::Connecting;
    announced_ = false;
    error_.clear();
    return true;
}

// Process pending network events.
// Time O(bytes + frames + T), space O(bytes + S) (including callbacks).
int Dialer::poll(TransportHandler& handler, int timeoutMillis) {
    if (!connection_ || !connection_->open()) return 0;
    if (failReported(handler)) return 0;
    // Ignored, as in Listener::poll: the handshake and every byte after it
    // arrive from the JavaScript event loop, which is not running while this
    // call is on the stack.
    (void)timeoutMillis;

    const web::State channel = web::state(connection_->fd());
    if (state_ == State::Connecting) {
        if (channel == web::State::Closed) {
            const std::string reason = web::error(connection_->fd());
            fail(reason.empty() ? "connection closed" : reason, &handler);
            return 0;
        }
        if (channel != web::State::Open) return 0;
        state_ = State::Connected;
        announced_ = true;
        handler.onConnect(*connection_);
    }

    // Read BEFORE acting on a close, and before writing, which fails on a
    // closed channel. A server with something to say on its way out -- why
    // this session was replaced, why the handshake was refused -- sends it and
    // hangs up in the same breath, and here the close is often already visible
    // in the poll that first sees those bytes. The channel keeps them (the
    // receive queue drains before it reports the end), so they are delivered
    // first and readAvailable reports the close once they are gone. Checking
    // the channel's state up front instead threw that last word away.
    std::string error;
    int delivered = 0;
    const bool alive = connection_->readAvailable(error);
    while (connection_ && connection_->nextFrame(frameScratch_)) {
        ByteReader reader(frameScratch_.data(), frameScratch_.size());
        handler.onMessage(*connection_, reader);
        ++delivered;
    }
    // A handler may hang up from inside onMessage. That was its decision, and
    // there is no close left to report on top of it.
    if (!connection_) return delivered;
    if (!alive) {
        fail(error.empty() ? "disconnected" : error, &handler);
        return delivered;
    }

    if (connection_->wantsWrite() && beforeWrite) beforeWrite();
    if (!connection_->writeAvailable(error)) {
        fail(error.empty() ? "write failed" : error, &handler);
    }
    return delivered;
}

#else

// Open a network connection.
// Time O(items + bytes), space O(bytes).
bool Dialer::connect(const std::string& host, std::uint16_t port, std::string& errorOut) {
    disconnect();

    if (secure && !serverLink) {
        errorOut = "this build speaks no TLS";
        state_ = State::Failed;
        error_ = errorOut;
        return false;
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* results = nullptr;
    const std::string service = std::to_string(port);
    const int rc = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &results);
    if (rc != 0 || !results) {
        errorOut = "cannot resolve " + host + ": " + ::gai_strerror(rc);
        state_ = State::Failed;
        error_ = errorOut;
        return false;
    }

    int fd = -1;
    for (addrinfo* it = results; it; it = it->ai_next) {
        fd = ::socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) continue;
        if (!setNonBlocking(fd)) {
            ::close(fd);
            fd = -1;
            continue;
        }
        setNoDelay(fd);

        const int result = ::connect(fd, it->ai_addr, it->ai_addrlen);
        // EINPROGRESS is the expected answer for a non-blocking connect; the
        // handshake finishes when poll() reports the socket writable.
        if (result == 0 || errno == EINPROGRESS) break;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(results);

    if (fd < 0) {
        errorOut = "cannot connect to " + host + ":" + service + ": " + std::strerror(errno);
        state_ = State::Failed;
        error_ = errorOut;
        return false;
    }

    connection_ = std::make_unique<Connection>(fd, 1, host + ":" + service);
    connection_->maxFrameBytes = maxFrameBytes;
    state_ = State::Connecting;
    announced_ = false;
    error_.clear();
    return true;
}

// Process pending network events.
// Time O(bytes + frames + T), space O(bytes + S) (including callbacks).
int Dialer::poll(TransportHandler& handler, int timeoutMillis) {
    if (!connection_ || !connection_->open()) return 0;
    if (failReported(handler)) return 0;
    if (upgrading_ && steadyMillis() - upgradeSinceMillis_ > kHandshakeMillis) {
        fail("websocket upgrade timed out", &handler);
        return 0;
    }

    short events = POLLIN;
    if ((state_ == State::Connecting && !upgrading_) || connection_->wantsWrite()) events |= POLLOUT;

    pollfd fd{connection_->fd(), events, 0};
    const int ready = ::poll(&fd, 1, timeoutMillis);
    if (ready <= 0) return 0;

    if (state_ == State::Connecting && !upgrading_) {
        int soError = 0;
        socklen_t len = sizeof soError;
        ::getsockopt(connection_->fd(), SOL_SOCKET, SO_ERROR, &soError, &len);
        if (soError != 0) {
            fail(std::strerror(soError), &handler);
            return 0;
        }
        if (fd.revents & (POLLOUT | POLLIN)) {
            if (!wsPath().empty()) {
                // A link is a WebSocket: the upgrade first, and the handler
                // hears of it once that is answered (below).
                connection_->beginClientHandshake(wsPath());
                upgrading_ = true;
                upgradeSinceMillis_ = steadyMillis();
            } else {
                state_ = State::Connected;
                announced_ = true;
                handler.onConnect(*connection_);
            }
        }
    }

    std::string error;
    if ((fd.revents & POLLOUT) && connection_->wantsWrite() && beforeWrite) beforeWrite();
    if ((fd.revents & POLLOUT) && !connection_->writeAvailable(error)) {
        fail(error.empty() ? "write failed" : error, &handler);
        return 0;
    }

    int delivered = 0;
    if (fd.revents & (POLLIN | POLLHUP | POLLERR)) {
        const bool alive = connection_->readAvailable(error);
        if (alive && upgrading_ && connection_->ready()) {
            upgrading_ = false;
            state_ = State::Connected;
            announced_ = true;
            handler.onConnect(*connection_);
            if (!connection_) return 0;
        }
        while (connection_ && connection_->nextFrame(frameScratch_)) {
            ByteReader reader(frameScratch_.data(), frameScratch_.size());
            handler.onMessage(*connection_, reader);
            ++delivered;
        }
        if (!alive) {
            fail(error.empty() ? "disconnected" : error, &handler);
            return delivered;
        }
    }
    return delivered;
}

#endif // __EMSCRIPTEN__

// Close the connection.
// Time O(1), space O(1).
void Dialer::disconnect() {
    connection_.reset();
    state_ = State::Idle;
    announced_ = false;
    upgrading_ = false;
}

// Send the message.
// Time O(bytes + frames), space O(bytes).
void Dialer::send(const ByteWriter& message) {
    if (connection_) connection_->send(message);
}

// Report the failure.
// Time O(bytes + T), space O(bytes + S) (including onDisconnect()).
void Dialer::fail(const std::string& reason, TransportHandler* handler) {
    if (handler && connection_ && announced_) handler->onDisconnect(*connection_, reason);
    upgrading_ = false;
    connection_.reset();
    state_ = State::Failed;
    error_ = reason;
}

// Flush the pending data.
// Time O(bytes + frames), space O(bytes).
void Dialer::flush() {
    if (!connection_ || !connection_->open() || state_ != State::Connected) return;
    if (connection_->failed()) return;
    if (connection_->wantsWrite() && beforeWrite) beforeWrite();
    std::string error;
    // Marked, not failed on the spot, for Listener::flush's reason: fail()
    // with no handler took the connection away without onDisconnect, so the
    // client went on holding the world view, chat bubbles and admin dashboard
    // of a socket that was gone. The next poll() reports it (failReported).
    if (!connection_->writeAvailable(error)) connection_->markFailed(error);
}

// Check the fail reported.
// Time O(bytes + T), space O(bytes + S) (including fail()).
bool Dialer::failReported(TransportHandler& handler) {
    if (!connection_ || !connection_->failed()) return false;
    // Copied: fail() destroys the connection that holds it.
    const std::string reason = connection_->failure_;
    fail(reason, &handler);
    return true;
}

} // namespace flix::net
