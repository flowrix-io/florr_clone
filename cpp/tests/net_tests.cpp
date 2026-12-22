// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

#include "shared/net/bytebuffer.h"
#include "shared/net/protocol.h"
#include "shared/net/transport.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace flix;
using namespace flix::net;

// ---------------------------------------------------------------------------
// ByteWriter / ByteReader
// ---------------------------------------------------------------------------

// Check that bytebuffer round trips every scalar.
// Time O(bytes), space O(bytes).
TEST(bytebuffer_round_trips_every_scalar) {
    ByteWriter w;
    w.u8(0xAB);
    w.i8(-42);
    w.u16(0xBEEF);
    w.i16(-12345);
    w.u32(0xDEADBEEF);
    w.i32(-2000000000);
    w.u64(0x0123456789ABCDEFull);
    w.i64(-9000000000000LL);
    w.f32(1.5f);
    w.f64(-2.25);
    w.boolean(true);
    w.boolean(false);
    w.str("hello \xC3\xA9 world");

    ByteReader r(w.data(), w.size());
    CHECK_EQ(r.u8(), std::uint8_t(0xAB));
    CHECK_EQ(r.i8(), std::int8_t(-42));
    CHECK_EQ(r.u16(), std::uint16_t(0xBEEF));
    CHECK_EQ(r.i16(), std::int16_t(-12345));
    CHECK_EQ(r.u32(), std::uint32_t(0xDEADBEEF));
    CHECK_EQ(r.i32(), std::int32_t(-2000000000));
    CHECK_EQ(r.u64(), std::uint64_t(0x0123456789ABCDEFull));
    CHECK_EQ(r.i64(), std::int64_t(-9000000000000LL));
    CHECK_NEAR(r.f32(), 1.5, 1e-9);
    CHECK_NEAR(r.f64(), -2.25, 1e-12);
    CHECK_EQ(r.boolean(), true);
    CHECK_EQ(r.boolean(), false);
    CHECK_EQ(r.str(), std::string("hello \xC3\xA9 world"));
    CHECK(r.ok());
    CHECK_EQ(r.remaining(), std::size_t(0));
}

// Check that varint round trips and spends bytes by magnitude.
// Time O(1), space O(1).
TEST(varint_round_trips_and_spends_bytes_by_magnitude) {
    const std::uint32_t values[] = {0, 1, 127, 128, 16383, 16384, 2097151, 2097152,
                                    268435455, 268435456, 0xFFFFFFFFu};
    const std::size_t widths[] = {1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5};
    for (std::size_t i = 0; i < std::size(values); ++i) {
        ByteWriter w;
        w.varU32(values[i]);
        CHECK_EQ(w.size(), widths[i]);
        ByteReader r(w.data(), w.size());
        CHECK_EQ(r.varU32(), values[i]);
        CHECK(r.ok());
        CHECK_EQ(r.remaining(), std::size_t(0));
    }
}

// Check that an overlong varint fails the reader.
// Time O(1), space O(1).
TEST(an_overlong_varint_fails_the_reader) {
    // Five continuation bytes: a sixth would be needed, and no u32 has one.
    const std::uint8_t endless[] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x01};
    ByteReader r(reinterpret_cast<const std::byte*>(endless), sizeof endless);
    CHECK_EQ(r.varU32(), std::uint32_t(0));
    CHECK(!r.ok());
    // A fifth byte carrying more than the four bits a u32 has left.
    const std::uint8_t wide[] = {0xFF, 0xFF, 0xFF, 0xFF, 0x1F};
    ByteReader r2(reinterpret_cast<const std::byte*>(wide), sizeof wide);
    CHECK_EQ(r2.varU32(), std::uint32_t(0));
    CHECK(!r2.ok());
    // And one cut short.
    const std::uint8_t cut[] = {0x80, 0x80};
    ByteReader r3(reinterpret_cast<const std::byte*>(cut), sizeof cut);
    r3.varU32();
    CHECK(!r3.ok());
}

// Check that reading past the end fails softly.
// Time O(1), space O(1).
TEST(reading_past_the_end_fails_softly) {
    ByteWriter w;
    w.u16(7);
    ByteReader r(w.data(), w.size());
    CHECK_EQ(r.u16(), std::uint16_t(7));
    CHECK(r.ok());
    // Past the end: zeroes, a sticky failure flag, and no out-of-bounds read.
    CHECK_EQ(r.u32(), std::uint32_t(0));
    CHECK(!r.ok());
    CHECK_EQ(r.str(), std::string());
    CHECK_EQ(r.remaining(), std::size_t(0));
}

// Check that truncated string length does not overrun.
// Time O(bytes), space O(bytes).
TEST(truncated_string_length_does_not_overrun) {
    ByteWriter w;
    w.u16(5000);          // claims 5000 bytes follow
    w.raw("abc", 3);      // but only 3 do
    ByteReader r(w.data(), w.size());
    CHECK_EQ(r.str(), std::string());
    CHECK(!r.ok());
}

// Check that quantised angles survive the round trip.
// Time O(1), space O(1).
TEST(quantised_angles_survive_the_round_trip) {
    for (int i = -720; i <= 720; i += 7) {
        const double radians = i * kPi / 180.0;
        ByteWriter w;
        w.angle(radians);
        ByteReader r(w.data(), w.size());
        const double back = r.angle();
        // One step is tau/65536; allow two for the rounding at each end.
        CHECK_NEAR(std::fabs(wrapAngle(back - radians)), 0.0, 2.0 * kTau / 65536.0);
    }
}

// Check that unit ratios clamp and round trip.
// Time O(1), space O(1).
TEST(unit_ratios_clamp_and_round_trip) {
    ByteWriter w;
    w.unitByte(0.0); w.unitByte(1.0); w.unitByte(0.5);
    w.unitByte(-3.0); w.unitByte(9.0);       // out of range must clamp
    w.unitShort(0.3333);
    ByteReader r(w.data(), w.size());
    CHECK_NEAR(r.unitByte(), 0.0, 1e-9);
    CHECK_NEAR(r.unitByte(), 1.0, 1e-9);
    CHECK_NEAR(r.unitByte(), 0.5, 1.0 / 255.0);
    CHECK_NEAR(r.unitByte(), 0.0, 1e-9);
    CHECK_NEAR(r.unitByte(), 1.0, 1e-9);
    CHECK_NEAR(r.unitShort(), 0.3333, 1.0 / 65535.0);
}

// Check that positions keep sub pixel accuracy at the world edge.
// Time O(1), space O(1).
TEST(positions_keep_sub_pixel_accuracy_at_the_world_edge) {
    ByteWriter w;
    w.position({59999.75, -59999.75});
    ByteReader r(w.data(), w.size());
    const Vec2 back = r.position();
    // f32 resolves to ~0.004 at 60k, far under a drawn pixel.
    CHECK_NEAR(back.x, 59999.75, 0.01);
    CHECK_NEAR(back.y, -59999.75, 0.01);
}

// Check that reserved counts can be patched after the fact.
// Time O(1), space O(1).
TEST(reserved_counts_can_be_patched_after_the_fact) {
    ByteWriter w;
    const std::size_t countAt = w.reserveU16();
    std::uint16_t written = 0;
    for (int i = 0; i < 5; ++i) { w.u32(static_cast<std::uint32_t>(i)); ++written; }
    w.patchU16(countAt, written);

    ByteReader r(w.data(), w.size());
    CHECK_EQ(r.u16(), std::uint16_t(5));
    for (int i = 0; i < 5; ++i) CHECK_EQ(r.u32(), std::uint32_t(i));
    CHECK(r.ok());
}

// Check that input frames round trip through the wire.
// Time O(1), space O(1).
TEST(input_frames_round_trip_through_the_wire) {
    InputFrame sent;
    sent.sequence = 123456;
    sent.moveAngle = 1.234;
    sent.moveStrength = 0.75;
    sent.aimAngle = -2.5;
    sent.flags = InputAttack;
    sent.aimDistance = 640;

    ByteWriter w;
    sent.write(w);
    ByteReader r(w.data(), w.size());
    const InputFrame got = InputFrame::read(r);

    CHECK_EQ(got.sequence, sent.sequence);
    CHECK_NEAR(std::fabs(wrapAngle(got.moveAngle - sent.moveAngle)), 0.0, 1e-3);
    CHECK_NEAR(got.moveStrength, sent.moveStrength, 1.0 / 255.0);
    CHECK_NEAR(std::fabs(wrapAngle(got.aimAngle - sent.aimAngle)), 0.0, 1e-3);
    CHECK_EQ(got.aimDistance, sent.aimDistance);
    CHECK(got.attacking());
    CHECK(!got.defending());
    CHECK(r.ok());
}

// Check that content hash detects a changed config.
// Time O(bytes), space O(1).
TEST(content_hash_detects_a_changed_config) {
    const std::uint32_t a = contentHash("{\"bee\":{\"damage\":50}}");
    const std::uint32_t b = contentHash("{\"bee\":{\"damage\":51}}");
    CHECK(a != b);
    CHECK_EQ(a, contentHash("{\"bee\":{\"damage\":50}}"));
    // Chaining lets several files fold into one handshake value.
    CHECK(contentHash("second", a) != contentHash("second"));
}

// ---------------------------------------------------------------------------
// Transport
// ---------------------------------------------------------------------------

namespace {

struct Recorder : TransportHandler {
    std::vector<std::string> connects;
    std::vector<std::string> messages;
    std::vector<std::string> disconnects;
    std::vector<ConnectionId> ids;

    // Handle a new connection.
    // Time O(1), space O(1) (amortized).
    void onConnect(Connection& c) override {
        connects.push_back(c.peer());
        ids.push_back(c.id());
    }
    // Process an incoming message.
    // Time O(T), space O(S).
    void onMessage(Connection& c, ByteReader& r) override {
        messages.push_back(r.str());
    }
    // Clean up after a disconnect.
    // Time O(T), space O(S).
    void onDisconnect(Connection& c, const std::string& reason) override {
        disconnects.push_back(reason);
    }
};

// Get the text frame.
// Time O(bytes), space O(bytes).
ByteWriter textFrame(const std::string& s) {
    ByteWriter w;
    w.str(s);
    return w;
}

/// Pumps both ends until `done` holds or the budget runs out. Returns whether
/// the condition was reached, so a hung test fails rather than blocking CI.
/// Run the test until the expected update arrives.
/// Time O(T), space O(S) (including poll() and flush()).
template <class F>
bool pump(Listener& server, Recorder& serverSide, Dialer& client, Recorder& clientSide, F done) {
    for (int i = 0; i < 400; ++i) {
        server.poll(serverSide, 2);
        client.poll(clientSide, 2);
        server.flush();
        client.flush();
        if (done()) return true;
    }
    return false;
}

/// Binds an ephemeral port by trying a range; a fixed port would collide with
/// a previous run's socket still in TIME_WAIT.
/// Start on free port.
/// Time O(bytes + connections), space O(bytes).
bool startOnFreePort(Listener& listener, std::uint16_t& portOut) {
    std::string error;
    for (std::uint16_t port = 47800; port < 47860; ++port) {
        if (listener.start(port, error)) { portOut = port; return true; }
    }
    return false;
}

} // namespace

// Check that transport delivers messages both directions.
// Time O(bytes + T), space O(bytes + S).
TEST(transport_delivers_messages_both_directions) {
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }

    Recorder serverSide, clientSide;
    Dialer client;
    std::string error;
    CHECK(client.connect("127.0.0.1", port, error));

    CHECK(pump(server, serverSide, client, clientSide,
               // Check the connection state.
               // Callback time O(1), space O(1).
               [&] { return client.connected() && serverSide.connects.size() == 1; }));

    client.send(textFrame("hello from client"));
    CHECK(pump(server, serverSide, client, clientSide,
               // Check whether the count matches.
               // Callback time O(1), space O(1).
               [&] { return serverSide.messages.size() == 1; }));
    CHECK_EQ(serverSide.messages[0], std::string("hello from client"));

    // Inspect each connection.
    // Callback time O(bytes + frames), space O(bytes).
    server.each([](Connection& c) { c.send(textFrame("hello from server")); });
    CHECK(pump(server, serverSide, client, clientSide,
               // Check whether the count matches.
               // Callback time O(1), space O(1).
               [&] { return clientSide.messages.size() == 1; }));
    CHECK_EQ(clientSide.messages[0], std::string("hello from server"));
}

// Check that transport preserves message boundaries under batching.
// Time O(bytes + T), space O(bytes + S).
TEST(transport_preserves_message_boundaries_under_batching) {
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }

    Recorder serverSide, clientSide;
    Dialer client;
    std::string error;
    CHECK(client.connect("127.0.0.1", port, error));
    // Check whether the client is connected.
    // Callback time O(1), space O(1).
    CHECK(pump(server, serverSide, client, clientSide, [&] { return client.connected(); }));

    // Queue many frames at once: they coalesce into one TCP write, and the
    // reader must still split them back into exactly the frames that went in.
    const int kCount = 500;
    for (int i = 0; i < kCount; ++i) client.send(textFrame("msg-" + std::to_string(i)));

    CHECK(pump(server, serverSide, client, clientSide,
               // Check whether the count matches.
               // Callback time O(1), space O(1).
               [&] { return serverSide.messages.size() >= std::size_t(kCount); }));
    CHECK_EQ(serverSide.messages.size(), std::size_t(kCount));
    for (int i = 0; i < kCount; ++i) {
        CHECK_EQ(serverSide.messages[static_cast<std::size_t>(i)], "msg-" + std::to_string(i));
    }
}

// Check that transport reassembles a frame split across reads.
// Time O(T), space O(S) (including startOnFreePort() and connect()).
TEST(transport_reassembles_a_frame_split_across_reads) {
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }

    Recorder serverSide, clientSide;
    Dialer client;
    std::string error;
    CHECK(client.connect("127.0.0.1", port, error));
    // Check whether the client is connected.
    // Callback time O(1), space O(1).
    CHECK(pump(server, serverSide, client, clientSide, [&] { return client.connected(); }));

    // Far larger than one read chunk, so it necessarily arrives in pieces.
    const std::string big(60000, 'x');
    client.send(textFrame(big));

    CHECK(pump(server, serverSide, client, clientSide,
               // Check whether the count matches.
               // Callback time O(1), space O(1).
               [&] { return serverSide.messages.size() == 1; }));
    CHECK_EQ(serverSide.messages[0].size(), std::size_t(60000));
}

// Check that transport reports disconnect when the peer goes away.
// Time O(T), space O(S) (including startOnFreePort() and connect()).
TEST(transport_reports_disconnect_when_the_peer_goes_away) {
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }

    Recorder serverSide, clientSide;
    {
        Dialer client;
        std::string error;
        CHECK(client.connect("127.0.0.1", port, error));
        CHECK(pump(server, serverSide, client, clientSide,
                   // Check whether the count matches.
                   // Callback time O(1), space O(1).
                   [&] { return serverSide.connects.size() == 1; }));
    }   // client destructor closes the socket

    for (int i = 0; i < 200 && serverSide.disconnects.empty(); ++i) server.poll(serverSide, 2);
    CHECK_EQ(serverSide.disconnects.size(), std::size_t(1));
    CHECK_EQ(server.connectionCount(), std::size_t(0));
}

// Check that dialer fails cleanly against a dead port.
// Time O(T), space O(S) (including connect() and poll()).
TEST(dialer_fails_cleanly_against_a_dead_port) {
    Recorder clientSide;
    Dialer client;
    std::string error;
    // Nothing is listening here; the connect must resolve to Failed rather
    // than hanging the caller's frame loop.
    client.connect("127.0.0.1", 47999, error);
    for (int i = 0; i < 200 && client.state() == Dialer::State::Connecting; ++i) {
        client.poll(clientSide, 2);
    }
    CHECK(client.state() != Dialer::State::Connected);
    CHECK(!client.connected());
}

// Check that oversized length prefix is refused.
// Time O(T), space O(S) (including startOnFreePort() and poll()).
TEST(oversized_length_prefix_is_refused) {
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }

    Recorder serverSide;

    // A raw socket, so the bogus framing goes on the wire verbatim rather than
    // being produced by our own (correct) writer.
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    CHECK(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);

    for (int i = 0; i < 50 && serverSide.connects.empty(); ++i) server.poll(serverSide, 2);
    CHECK_EQ(serverSide.connects.size(), std::size_t(1));

    // Claim a gigabyte. The server must drop the connection rather than
    // reserve the memory, and must never surface it as a message.
    const std::uint32_t bogus = 0x40000000u;
    CHECK(::send(fd, &bogus, sizeof bogus, 0) == static_cast<ssize_t>(sizeof bogus));

    for (int i = 0; i < 300 && serverSide.disconnects.empty(); ++i) server.poll(serverSide, 2);
    CHECK_EQ(serverSide.disconnects.size(), std::size_t(1));
    CHECK(serverSide.messages.empty());
    CHECK_EQ(server.connectionCount(), std::size_t(0));
    ::close(fd);
}

namespace {

/// A raw client socket on `port`, accepted by `server` before it returns.
/// Get the raw peer.
/// Time O(T), space O(S) (including poll()).
int rawPeer(Listener& server, Recorder& serverSide, std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    for (int i = 0; i < 50 && serverSide.connects.empty(); ++i) server.poll(serverSide, 2);
    return fd;
}

/// More than loopback's buffers hold, so a peer that never reads leaves the
/// connection with output queued for as long as the test runs.
/// Queue the more than the peer will read.
/// Time O(T), space O(S) (including each() and flush()).
void queueMoreThanThePeerWillRead(Listener& server) {
    server.maxPendingBytes = 256u << 20;
    const std::string chunk(60000, 'x');
    // Count matching connections.
    // Callback time O(bytes + frames), space O(bytes).
    server.each([&](Connection& c) {
        for (int i = 0; i < 600; ++i) c.send(textFrame(chunk));
    });
    for (int i = 0; i < 20; ++i) server.flush();
}

} // namespace

// A refused prefix used to mark the connection for a graceful close, which
// waits for its output to drain -- and a peer that never reads never lets it,
// so the connection stayed, appending every read to a buffer the refused
// prefix would never let it frame.
// Check that an oversized prefix is refused with output still queued.
// Time O(bytes + T), space O(S).
TEST(an_oversized_prefix_is_refused_with_output_still_queued) {
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }
    Recorder serverSide;
    const int fd = rawPeer(server, serverSide, port);
    CHECK(fd >= 0);
    CHECK_EQ(serverSide.connects.size(), std::size_t(1));

    queueMoreThanThePeerWillRead(server);
    const std::uint32_t bogus = 0x40000000u;
    CHECK(::send(fd, &bogus, sizeof bogus, 0) == static_cast<ssize_t>(sizeof bogus));

    for (int i = 0; i < 300 && serverSide.disconnects.empty(); ++i) server.poll(serverSide, 2);
    CHECK_EQ(serverSide.disconnects.size(), std::size_t(1));
    if (!serverSide.disconnects.empty()) {
        CHECK(serverSide.disconnects[0].find("refused") != std::string::npos);
    }
    CHECK_EQ(server.connectionCount(), std::size_t(0));
    ::close(fd);
}

// Once the server is done with a connection, nothing more it says reaches
// the handler -- a replaced session's socket must not act while it drains.
// Check that a closing connection is not listened to.
// Time O(T), space O(S) (including startOnFreePort() and rawPeer()).
TEST(a_closing_connection_is_not_listened_to) {
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }
    Recorder serverSide;
    const int fd = rawPeer(server, serverSide, port);
    CHECK(fd >= 0);

    queueMoreThanThePeerWillRead(server);
    // Inspect each connection.
    // Callback time O(1), space O(1).
    server.each([](Connection& c) { c.closeGracefully(); });

    const ByteWriter said = textFrame("after the close");
    const std::uint32_t length = static_cast<std::uint32_t>(said.size());
    CHECK(::send(fd, &length, sizeof length, 0) == static_cast<ssize_t>(sizeof length));
    CHECK(::send(fd, said.data(), said.size(), 0) == static_cast<ssize_t>(said.size()));

    for (int i = 0; i < 100; ++i) server.poll(serverSide, 2);
    CHECK(serverSide.messages.empty());
    ::close(fd);
}

// A frame is as old as the read that COMPLETED it, which is what the ping
// readout is timed from (NetClient::handlePong): a frame whose last bytes came
// well after its first must not be dated by the first.
// Check that a frame is dated by the read that completed it.
// Time O(bytes + items + T), space O(bytes + items + S) (amortized).
TEST(a_frame_is_dated_by_the_read_that_completed_it) {
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }

    struct AgeRecorder : Recorder {
        std::vector<double> ages;
        // Process an incoming message.
        // Time O(T), space O(S).
        void onMessage(Connection& c, ByteReader& r) override {
            Recorder::onMessage(c, r);
            ages.push_back(c.frameAgeMillis());
        }
    } serverSide;

    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    CHECK(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    for (int i = 0; i < 50 && serverSide.connects.empty(); ++i) server.poll(serverSide, 2);
    CHECK_EQ(serverSide.connects.size(), std::size_t(1));

    // Two frames as the wire carries them: a length prefix, then the bytes.
    std::vector<std::byte> wire;
    for (const std::string& text : {std::string("first"), std::string("second, in two parts")}) {
        const ByteWriter w = textFrame(text);
        const auto length = static_cast<std::uint32_t>(w.size());
        const auto* prefix = reinterpret_cast<const std::byte*>(&length);
        wire.insert(wire.end(), prefix, prefix + sizeof length);
        wire.insert(wire.end(), w.data(), w.data() + w.size());
    }
    // The first frame whole and a few bytes of the second, which then waits.
    const std::size_t firstPart = textFrame("first").size() + 4 + 6;
    CHECK(::send(fd, wire.data(), firstPart, 0) == static_cast<ssize_t>(firstPart));
    for (int i = 0; i < 100 && serverSide.messages.empty(); ++i) server.poll(serverSide, 2);
    CHECK_EQ(serverSide.messages.size(), std::size_t(1));

    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const std::size_t rest = wire.size() - firstPart;
    CHECK(::send(fd, wire.data() + firstPart, rest, 0) == static_cast<ssize_t>(rest));
    for (int i = 0; i < 100 && serverSide.messages.size() < 2; ++i) server.poll(serverSide, 2);
    CHECK_EQ(serverSide.messages.size(), std::size_t(2));
    CHECK_EQ(serverSide.messages[1], std::string("second, in two parts"));
    // Read just now, not 60 ms ago with its first bytes.
    CHECK(serverSide.ages.size() == 2 && serverSide.ages[1] < 30.0);
    ::close(fd);
}

// A write that fails in flush() -- outside poll(), where the handler cannot be
// told -- used to close the socket on the spot. The next poll() then erased the
// closed connection without drop(), so onDisconnect never ran, and the game
// server kept that connection's session and the flower it steered, with no
// socket behind either, for good. Both ends now leave the report, and the
// close, to the next poll().
//
// The peer makes the write fail the way a closing game window does: it closes
// with bytes it never read, which the kernel answers with a reset, and the
// first send() after a reset fails.

// Check that listener reports a connection whose flush found it dead.
// Time O(T), space O(S) (including startOnFreePort() and poll()).
TEST(listener_reports_a_connection_whose_flush_found_it_dead) {
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }

    Recorder serverSide;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    CHECK(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    for (int i = 0; i < 50 && serverSide.connects.empty(); ++i) server.poll(serverSide, 2);
    CHECK_EQ(serverSide.ids.size(), std::size_t(1));
    if (serverSide.ids.empty()) { ::close(fd); return; }
    const ConnectionId id = serverSide.ids[0];

    // Bytes the peer will never read, then the close: a reset.
    server.find(id)->send(textFrame("unread"));
    server.flush();
    ::usleep(20 * 1000);
    ::close(fd);
    ::usleep(20 * 1000);

    // The flush that meets the reset. Nothing is reported from here -- the
    // handler's contract is that it hears from poll() -- but the connection
    // must still be listed, and open, for that poll to report it.
    server.find(id)->send(textFrame("into a dead socket"));
    server.flush();
    CHECK(serverSide.disconnects.empty());
    CHECK(server.find(id) != nullptr);
    CHECK(server.find(id) != nullptr && server.find(id)->open());

    server.poll(serverSide, 0);
    CHECK_EQ(serverSide.disconnects.size(), std::size_t(1));
    CHECK_EQ(server.connectionCount(), std::size_t(0));
}

// Check that dialer reports a connection whose flush found it dead.
// Time O(T), space O(S) (including connect() and poll()).
TEST(dialer_reports_a_connection_whose_flush_found_it_dead) {
    // A bare listening socket for the far end, so it can close with unread
    // bytes -- a Listener reads everything it is sent before it closes.
    const int listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listenFd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    CHECK(::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    CHECK(::listen(listenFd, 1) == 0);
    socklen_t len = sizeof addr;
    CHECK(::getsockname(listenFd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const std::uint16_t port = ntohs(addr.sin_port);

    Recorder clientSide;
    Dialer client;
    std::string error;
    CHECK(client.connect("127.0.0.1", port, error));
    for (int i = 0; i < 200 && !client.connected(); ++i) client.poll(clientSide, 2);
    CHECK(client.connected());
    const int peer = ::accept(listenFd, nullptr, nullptr);
    CHECK(peer >= 0);

    client.send(textFrame("unread"));
    client.flush();
    ::usleep(20 * 1000);
    ::close(peer);
    ::usleep(20 * 1000);

    client.send(textFrame("into a dead socket"));
    client.flush();
    CHECK(clientSide.disconnects.empty());

    client.poll(clientSide, 0);
    CHECK_EQ(clientSide.disconnects.size(), std::size_t(1));
    CHECK(client.state() == Dialer::State::Failed);
    ::close(listenFd);
}

// ---------------------------------------------------------------------------
// WebSocket: the link between two servers of a sharded game
// ---------------------------------------------------------------------------

#include "shared/net/websocket.h"

// Check that websocket sha1 base64 and accept are the rfcs.
// Time O(items * bytes), space O(bytes).
TEST(websocket_sha1_base64_and_accept_are_the_rfcs) {
    CHECK_EQ(ws::base64(ws::sha1("abc")), std::string("qZk+NkcGgWq6PiVxeFDCbJzQ2J0="));
    CHECK_EQ(ws::base64(ws::sha1("")), std::string("2jmj7l5rSw0yVb/vlWAYkK/YBwk="));
    CHECK_EQ(ws::base64("f"), std::string("Zg=="));
    CHECK_EQ(ws::base64("fo"), std::string("Zm8="));
    CHECK_EQ(ws::base64("foo"), std::string("Zm9v"));
    // RFC 6455 section 1.3.
    CHECK_EQ(ws::acceptFor("dGhlIHNhbXBsZSBub25jZQ=="), std::string("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
}

// Check that websocket frames round trip masked and not at every length form.
// Time O(items + bytes), space O(items + bytes).
TEST(websocket_frames_round_trip_masked_and_not_at_every_length_form) {
    for (const std::size_t size : {std::size_t{0}, std::size_t{5}, std::size_t{125}, std::size_t{126},
                                   std::size_t{65535}, std::size_t{65536}, std::size_t{200000}}) {
        for (const bool mask : {false, true}) {
            std::vector<std::byte> payload(size);
            for (std::size_t i = 0; i < size; ++i) payload[i] = static_cast<std::byte>(i * 7);
            std::vector<std::byte> wire;
            ws::encode(wire, 0x2, payload.data(), payload.size(), mask);
            ws::Frame frame;
            std::size_t used = 0;
            std::string error;
            // Short of the whole frame, it waits.
            CHECK(ws::decode(wire.data(), wire.size() - 1, mask, frame, used, error) == ws::Decoded::NeedMore);
            CHECK(ws::decode(wire.data(), wire.size(), mask, frame, used, error) == ws::Decoded::Frame);
            CHECK_EQ(used, wire.size());
            CHECK(frame.payload == payload);
            // A server takes only masked frames, and a client only unmasked.
            CHECK(ws::decode(wire.data(), wire.size(), !mask, frame, used, error) == ws::Decoded::Error);
        }
    }
}

// Check that a game port takes a plain client and a link websocket side by side.
// Time O(paths + bytes + T), space O(bytes + S).
TEST(a_game_port_takes_a_plain_client_and_a_link_websocket_side_by_side) {
    Listener server;
    server.webSockets = true;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }

    struct Paths : Recorder {
        std::vector<std::string> paths;
        // Handle a new connection.
        // Time O(1), space O(1) (amortized).
        void onConnect(Connection& c) override {
            Recorder::onConnect(c);
            paths.push_back(c.path());
        }
        // Process an incoming message.
        // Time O(bytes + frames), space O(bytes) (amortized).
        void onMessage(Connection& c, ByteReader& r) override {
            const std::string text = r.str();
            messages.push_back(text);
            c.send(textFrame("echo " + text));
        }
    } serverSide;
    Recorder plainSide, linkSide;
    Dialer plain, link;
    link.serverLink = true;
    std::string error;
    CHECK(plain.connect("127.0.0.1", port, error));
    CHECK(link.connect("127.0.0.1", port, error));
    plain.send(textFrame("from a client"));
    // Check the pump all.
    // Callback time O(T), space O(S) (including poll() and flush()).
    const auto pumpAll = [&](auto done) {
        for (int i = 0; i < 400; ++i) {
            server.poll(serverSide, 2);
            plain.poll(plainSide, 2);
            link.poll(linkSide, 2);
            server.flush();
            plain.flush();
            link.flush();
            if (done()) return true;
        }
        return false;
    };
    // The link is announced to its own end only once the upgrade is answered.
    // Check the connection state.
    // Callback time O(1), space O(1).
    CHECK(pumpAll([&] { return link.connected() && linkSide.connects.size() == 1; }));
    // More than one WebSocket frame carries, so the stream crosses in several
    // and its frames straddle them.
    const std::string big(60000, 'y');
    link.send(textFrame("from a server"));
    for (int i = 0; i < 3; ++i) link.send(textFrame(big));
    // Check whether the count matches.
    // Callback time O(1), space O(1).
    CHECK(pumpAll([&] { return plainSide.messages.size() == 1 && linkSide.messages.size() == 4; }));
    CHECK_EQ(serverSide.paths.size(), std::size_t{2});
    CHECK(std::find(serverSide.paths.begin(), serverSide.paths.end(), std::string("/link")) !=
          serverSide.paths.end());
    CHECK(std::find(serverSide.paths.begin(), serverSide.paths.end(), std::string()) != serverSide.paths.end());
    if (plainSide.messages.size() == 1) CHECK_EQ(plainSide.messages[0], std::string("echo from a client"));
    if (linkSide.messages.size() == 4) {
        CHECK_EQ(linkSide.messages[0], std::string("echo from a server"));
        for (int i = 1; i < 4; ++i) CHECK_EQ(linkSide.messages[static_cast<std::size_t>(i)], "echo " + big);
    }
    // Its end is reported like any other's.
    link.disconnect();
    // Check whether the count matches.
    // Callback time O(1), space O(1).
    CHECK(pumpAll([&] { return serverSide.disconnects.size() == 1; }));
}

// Check that a link dialled at a port that is no websocket fails.
// Time O(T), space O(S) (including startOnFreePort() and connect()).
TEST(a_link_dialled_at_a_port_that_is_no_websocket_fails) {
    // A listener that takes only the plain framing reads the upgrade as a
    // length prefix, and refuses it.
    Listener server;
    std::uint16_t port = 0;
    if (!startOnFreePort(server, port)) { CHECK(false); return; }
    Recorder serverSide, clientSide;
    Dialer link;
    link.serverLink = true;
    std::string error;
    CHECK(link.connect("127.0.0.1", port, error));
    // Check the expected state.
    // Callback time O(1), space O(1).
    CHECK(pump(server, serverSide, link, clientSide, [&] { return link.state() == Dialer::State::Failed; }));
    CHECK(clientSide.connects.empty());
}
