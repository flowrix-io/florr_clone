#pragma once
// The transports available inside a JavaScript runtime, as a byte channel.
//
// Natively, transport.cpp moves bytes with socket(), connect(), accept() and
// recv(). Neither half of an emscripten build can: a browser tab has no TCP,
// and while emscripten can emulate BSD sockets over a WebSocket, that emulation
// offers WebSocket and nothing else. This is the seam that lets the same
// Connection/Listener/Dialer speak whatever the runtime actually has:
//
//   WebTransport   HTTP/3 over QUIC, when the runtime implements it, the page
//                  is a secure context, and the server advertises it. One
//                  bidirectional stream carries everything.
//   WebSocket      always available, and the fallback whenever anything about
//                  the WebTransport attempt does not work out.
//   loopback       a pair of queues, when the server is in the same page as
//                  the client. listen() in a page registers an in-page
//                  listener on its port, and a connect() to 127.0.0.1 or
//                  localhost on that port reaches it without touching the
//                  network. This is how the single-file offline build plays:
//                  one wasm carrying both halves, talking to itself.
//
// All three are presented here as an ordered byte stream, because that is what the
// layer above already expects: transport.cpp's `[u32 length][payload]` framing
// is what finds message boundaries, and it does so identically whether the
// bytes arrived as discrete WebSocket messages or as a QUIC stream that split
// and coalesced them however it liked.
//
// Everything is non-blocking. connect() and listen() return immediately and
// the handshake finishes later; state() is how the caller finds out, polled
// once a frame, because neither runtime lets us block and wait.
//
// Natively there is no JavaScript runtime under any of this: every call is a
// stub that fails, and transport.cpp uses its sockets instead.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstddef>
#include <cstdint>
#include <string>

#include "shared/net/forwarded.h"

namespace flix::net::web {

/// No channel. Returned by every call that could not produce one.
inline constexpr int kInvalid = -1;

enum class State : int {
    Connecting = 0,
    Open = 1,
    Closed = 2,
};

/// Starts a client connection to `host`:`port`. Deliberately not a URL: which
/// scheme and which transport are finally used is this layer's decision, not
/// the caller's, and a page inherits its own -- a client served over https
/// must not dial ws://, which the browser would refuse anyway.
///
/// Returns a channel in State::Connecting, or kInvalid. The transport is
/// chosen while it connects: /transport-info is asked what the server offers,
/// WebTransport is tried when everything allows it, and WebSocket is used
/// otherwise or after any failure. A `path`: a WebSocket at it and nothing
/// else, no /transport-info and no WebTransport -- /link, for a server of a
/// sharded game dialling another's game port, or /reach for the gateway's
/// check of a server's domain. Both use wss when `secure` is set.
/// Open a network channel.
/// Time O(bytes), space O(bytes).
int connect(const std::string& host, std::uint16_t port, const std::string& path = {},
            bool secure = false);

/// Starts a server listener on `port`.
///
/// `certPath`/`keyPath` name the TLS material. Both empty means "find it": the
/// conventional pair names are looked for in the working directory, as the
/// TypeScript server did, and a real certificate is preferred to a
/// development one. Finding none leaves the listener on plain HTTP and
/// WebSocket only -- WebTransport is secure-context only, so without a
/// certificate there is nothing to offer.
///
/// `webRoot` is the directory the client is served from over that same
/// HTTP(S) listener -- the web build's own files, by name, and nothing else
/// in it, because on a deployed box it also holds the live database and the
/// certificate's key (see onRequest in web_channel.cpp). Empty means the
/// directory the program was loaded from, which is where the client build
/// sits. One port serves the page, the WebSocket and the QUIC listener, so a
/// client is same-origin with its server and needs nothing else running.
///
/// In a page there is nothing to serve and nobody to bind for; the listener
/// is an in-page one that connect() calls from the same page resolve to, and
/// the certificate and web root are ignored.
///
/// Returns a listener handle, or kInvalid when the port is already listened
/// on in this runtime.
/// Listen for incoming connections.
/// Time O(bytes), space O(bytes).
int listen(std::uint16_t port, const std::string& bindHost, const std::string& certPath,
           const std::string& keyPath, const std::string& webRoot);

/// Space-separated public host:port pairs for browser handoffs. Replace the
/// listener's connect-src additions when the cluster's destinations change.
void setClusterHosts(int listener, const std::string& hosts);

/// The next accepted channel, or kInvalid when none is waiting.
/// Accept the next incoming connection.
/// Time O(pending), space O(1).
int accept(int listener);

// Read the channel's connection state.
// Time O(1), space O(1).
State state(int channel);

/// True for incoming bytes, a close, or a write whose backlog still needs
/// checking. The listener also services its own pending writes and closes.
bool needsService(int channel);

/// Copies up to `capacity` received bytes, all from the oldest delivery not
/// yet read -- never from two at once -- and sets `ageMillis` to how long ago
/// that delivery landed. Returns the count, 0 when nothing has arrived, and -1
/// when the channel is closed and drained.
/// Read the next network message.
/// Time O(bytes) amortized, space O(1).
int recv(int channel, void* buffer, int capacity, double& ageMillis);

/// Queues `size` bytes. False when the channel is not open.
/// Send the message.
/// Time O(bytes), space O(bytes).
bool send(int channel, const void* data, int size);

/// Bytes handed to the transport that are not yet on the wire. This is the
/// backpressure signal: the caller stops feeding a channel whose transport is
/// already behind, exactly as a native socket's EAGAIN makes it stop.
/// Count bytes waiting to be sent.
/// Time O(1), space O(1).
std::size_t buffered(int channel);

// Close the network channel.
// Time O(connections), space O(1).
void close(int channel);

/// The peer as the transport saw it, for logging. Never client-supplied.
/// Get the remote peer address.
/// Time O(bytes), space O(bytes).
std::string peer(int channel);

/// The forwarding headers of the WebSocket upgrade that opened `channel`, as
/// the client (or a proxy) sent them. Empty for every other kind of channel.
/// Read the forwarded address information.
/// Time O(bytes), space O(bytes).
ForwardedHeaders forwarded(int channel);

/// The path the WebSocket that opened `channel` asked for ("/ws", "/link"), or
/// empty for every other kind of channel.
/// Get the requested channel path.
/// Time O(bytes), space O(bytes).
std::string path(int channel);

/// Why a channel closed, when it closed for a reason worth reporting.
/// Read the last channel error.
/// Time O(bytes), space O(bytes).
std::string error(int channel);

} // namespace flix::net::web
