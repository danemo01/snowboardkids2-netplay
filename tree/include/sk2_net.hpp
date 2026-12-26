#pragma once

// SK2 network transport, version 1: per-port input streams, start agreement and desync detection between 2 to 4 machines.
//
// What it is: every machine ("endpoint") owns one or more of the four guest controller ports. Each endpoint sends the inputs
// of its own ports straight to every other endpoint (full mesh, plain UDP) and hands the session, for every port owned by
// someone else, a strictly ascending, gap-free stream of {frame, PadInput}, each frame exactly once. It also agrees on a
// common start instant, measures round-trip times, and compares state hashes of committed frames.
//
// What it is not: a lobby, NAT traversal, or encryption. It never predicts, never reorders game state, never touches guest
// memory, never calls into the frontend, starts no thread and reads no clock of its own: the caller polls it from one
// thread and injects the time (Clock) and the datagram transport (Link). No exception leaves this API.
//
// Session side in one paragraph (details: the transport report, "Integration"):
//   before tick 0:  set_ready(true); poll() until start_known(); tick t is due at start_time_us() + t * period
//   every tick t:   send_local(port, t, input) for every local port; poll();
//                   while (next(port, frame, input)) scheduler.add_confirmed(port, frame, input) for every remote port
//   at commit:      if (wants_hash(frame)) submit_hash(frame, hash)
//   always:         state() == State::failed -> stop the session and show error()
//
// The header has no dependency on any other project header. PadInput repeats sk2::rollback::PadInput field for field
// (buttons, x, y) on purpose: including sk2_rollback.hpp here would tie the transport to the session's internals.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sk2::net {

constexpr unsigned protocol_version = 2; // 2: the report carries the advantage in time
constexpr unsigned port_count = 4;            // guest controller ports
constexpr unsigned max_endpoints = 4;         // machines in a session
constexpr unsigned identity_size = 32;        // caller-supplied digest, compared byte for byte
constexpr std::size_t max_datagram = 1200;    // no datagram of this protocol is larger
constexpr std::size_t relay_overhead = 12;    // the envelope around a datagram that travels through the host (sk2_net_relay.hpp) or a relay server (sk2_net_room.hpp)
constexpr std::size_t max_wire = max_datagram + relay_overhead; // the largest datagram a socket link carries
constexpr unsigned relay_peer = max_endpoints;    // UdpLink: the peer index of a relay server, which is no endpoint (sk2_net_room.hpp)
constexpr unsigned link_peers = max_endpoints + 1; // UdpLink: the endpoints and that one
constexpr unsigned max_redundancy = 32;       // upper bound of Config::redundancy
constexpr unsigned repair_run = 32;           // frames in one repair block
constexpr unsigned max_hashes = 8;            // state hashes carried by one hash datagram
constexpr std::uint32_t send_history = 1024;  // unacknowledged frames kept per local port (34 s at 30 Hz)
constexpr std::uint32_t receive_window = 256; // frames held per remote port ahead of what next() has handed out
constexpr std::int8_t no_owner = -1;

// The input delay that fits a round trip. With a delay of d frames a machine sends its input for frame f at its tick f - d, so the
// peer holds it before its own tick f when the one-way latency is less than d periods. The margin covers jitter, the poll of
// the socket and what time sync leaves between the two tick clocks (0.1 period). 1..4: below 1 every input is predicted and
// corrected; above 4 the game no longer feels direct, and a link that slow is better played with rollbacks.
//   at 33.3 ms per tick: 1 up to a 46 ms round trip, 2 up to 113 ms, 3 up to 180 ms, 4 beyond.
constexpr std::uint32_t input_delay_margin_us = 10'000;
constexpr unsigned auto_input_delay(std::uint32_t round_trip_us, std::uint32_t period_us) noexcept {
    if (period_us == 0) return 1;
    const std::uint64_t need = static_cast<std::uint64_t>(round_trip_us) / 2 + input_delay_margin_us;
    const std::uint64_t frames = (need + period_us - 1) / period_us;
    return static_cast<unsigned>(frames < 1 ? 1 : frames > 4 ? 4 : frames);
}
// The largest round trip that `frames` frames of input delay cover (the inverse of auto_input_delay). With the frames of the
// prediction window added it is what rollbacks can still absorb before the game has to wait for an input.
//   at 33.3 ms per tick: 4 frames cover 246 ms; 4 + a window of 8 cover 780 ms.
constexpr std::uint32_t covered_round_trip_us(unsigned frames, std::uint32_t period_us) noexcept {
    const std::uint64_t one_way = static_cast<std::uint64_t>(frames) * period_us;
    if (one_way <= input_delay_margin_us) return 0;
    const std::uint64_t round_trip = 2 * (one_way - input_delay_margin_us);
    return round_trip > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<std::uint32_t>(round_trip);
}

// What a player owns of one frame, in guest units.
struct PadInput {
    std::uint16_t buttons = 0;
    std::int8_t x = 0, y = 0;
    bool operator==(const PadInput&) const = default;
};

// Monotonic time in microseconds. Injected so that tests are deterministic; the library has no other notion of time.
class Clock {
public:
    virtual ~Clock() = default;
    virtual std::uint64_t now_us() noexcept = 0;
};

// Datagram transport to the other endpoints, addressed by endpoint index. Unreliable, unordered, non-blocking.
// SEAM (encryption, authentication): a Link decorator that seals every datagram on send and opens it on receive goes
// exactly here; nothing above this interface would change. Version 1 has none: datagrams are plain and unauthenticated.
class Link {
public:
    virtual ~Link() = default;
    // False: not sent (would block, error). The protocol treats that as a lost datagram.
    virtual bool send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept = 0;
    // > 0: size of one datagram from `peer`; 0: nothing pending; < 0: transport error (treated as nothing pending).
    virtual int receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept = 0;
};

struct Config {
    unsigned endpoints = 2;  // machines, 2..4; endpoint 0 announces the start
    unsigned self = 0;       // this machine
    // Which endpoint owns each guest port; no_owner: nobody (a CPU or unused port, which the session feeds itself).
    // Every endpoint must own at least one port; one endpoint may own several (two local players on one machine).
    std::array<std::int8_t, port_count> port_owner{0, 1, no_owner, no_owner};
    // Digest of everything that must be equal on all machines (ROM, build, save, session pins, player count, delays,
    // window, ...). Built by the caller; the library only compares it and names the endpoint that differs.
    std::array<std::uint8_t, identity_size> identity{};
    // Non-zero and different on every start of the program (e.g. from std::random_device): stale datagrams of an earlier
    // run are told apart by it.
    std::uint32_t nonce = 0;
    unsigned redundancy = 8;     // N: every input datagram repeats up to the last N frames of each local port (1..32)
    unsigned hash_interval = 30; // K: state hashes are exchanged for frames that are multiples of K (1..255)
    // Timers, microseconds.
    std::uint64_t hello_interval_us = 100'000;  // handshake repeat
    std::uint64_t start_delay_us = 1'000'000;   // endpoint 0: from "everybody ready" to frame 0
    std::uint64_t start_resend_us = 50'000;     // endpoint 0: start announcement repeat until acknowledged
    std::uint64_t resend_interval_us = 50'000;  // unacknowledged inputs are repeated when no new frame went out for this long
    std::uint64_t ack_delay_us = 50'000;        // an acknowledgement waits this long for an input datagram to ride on
    std::uint64_t report_interval_us = 250'000; // ping / frame advantage / keep-alive
    std::uint64_t silent_us = 1'000'000;        // a peer not heard for this long is reported as silent (status only)
    std::uint64_t timeout_us = 10'000'000;      // after the start: a peer not heard for this long fails the session
    // Before the start: 0 waits forever; else the session fails when a peer has not been heard for this long (or never
    // since this endpoint exists). A peer that answers but is not ready yet is waited for.
    std::uint64_t connect_timeout_us = 0;
    // A finite session (a tape is played): the number of frames every port will send; 0: unbounded. With it, a peer that
    // says goodbye after all the frames of its ports have arrived has simply finished first: it is marked `gone`, nothing
    // more is expected from it or sent to it, and the session goes on with the others. Without it, or when frames are
    // still missing, a goodbye ends the session for everybody (Error::left). Not sent: every endpoint sets its own.
    std::uint64_t total_frames = 0;
};

enum class State : std::uint8_t {
    connecting, // waiting for every peer's matching hello (or for set_ready)
    ready,      // linked to every peer and ready; waiting for the start announcement
    starting,   // the start instant is known and lies in the future
    running,    // the start instant has passed
    failed,     // sticky: see error()
    closed,     // close() was called
};

enum class Error : std::uint8_t {
    none,
    config,       // invalid Config
    version,      // a peer speaks another protocol version
    identity,     // a peer's identity digest, port map, endpoint count or hash interval differs
    timeout,      // a peer fell silent for timeout_us, or was not heard for connect_timeout_us before the start
    left,         // a peer said goodbye after the start
    desync,       // a state hash differs
    backpressure, // a peer has not acknowledged send_history frames
    protocol,     // a peer contradicted itself (two different inputs for one frame)
    usage,        // the caller broke the contract (send_local out of order, ...)
};

struct PeerStatus {
    bool linked = false;  // a matching hello is held and the peer holds ours
    bool ready = false;   // the peer reported ready (or later)
    bool started = false; // the peer acknowledged the start
    bool silent = false;  // not heard for silent_us
    bool gone = false;    // a finite session: it has finished and said goodbye (not a failure)
    std::uint32_t rtt_us = 0, rtt_min_us = 0; // smoothed and minimum round trip; 0: no sample yet
    // Frame advantage for the session's time-sync policy: local = frames this endpoint has sent minus the newest frame
    // it holds from the peer; remote = the same quantity as the peer last reported it. Equal clocks give local == remote.
    std::int32_t local_advantage = 0, remote_advantage = 0;
    // The same in time, to a fraction of a frame: local = how long after this endpoint produced its own frame f the
    // peer's frame f arrived here (the smallest of the last few frames, so a delayed datagram does not count; negative:
    // it arrived before; a peer whose next frame is overdue counts as that late at once), remote = the same quantity as
    // the peer last reported it. Each is the one-way latency plus or minus the offset of the two tick clocks, so
    // (local - remote) / 2 is how far this endpoint's tick clock is ahead of the peer's, and equal values mean that both
    // see each other's inputs equally early. Valid when advantage_known.
    bool advantage_known = false;
    std::int32_t local_advantage_us = 0, remote_advantage_us = 0;
    std::uint64_t last_heard_us = 0;
    bool hash_verified = false;             // at least one hash was compared equal
    std::uint64_t hash_verified_frame = 0;  // newest frame whose hash was compared equal with this peer
    // Counters.
    std::uint64_t datagrams_sent = 0, datagrams_received = 0, bytes_sent = 0, bytes_received = 0, send_failures = 0;
    std::uint64_t input_frames_sent = 0;          // frames put on the wire, repeats included
    std::uint64_t input_frames_new = 0;           // frames accepted for the first time
    std::uint64_t input_frames_duplicate = 0;     // frames received again
    std::uint64_t input_frames_out_of_window = 0; // frames dropped because the session has not drained next()
    std::uint64_t repair_blocks_sent = 0, repair_frames_sent = 0; // blocks and frames resent from a peer's hole
    std::uint64_t hashes_compared = 0;
    // Datagrams that came from this peer's address and parsed, but name another sender or addressee than this session
    // expects (both games started with the same endpoint index, or with different address lists). Never accepted; the
    // last one's header is kept so that the session can say what is wrong.
    std::uint64_t misaddressed = 0;
    std::uint8_t misaddressed_from = 0, misaddressed_to = 0;
};

struct Counters {
    std::uint64_t malformed = 0; // datagrams that failed to parse or broke a protocol rule
    std::uint64_t foreign = 0;   // datagrams with another magic, version, addressee or run nonce
};

class Endpoint {
public:
    // Never throws. An invalid configuration gives state() == failed with Error::config.
    Endpoint(const Config& config, Link& link, Clock& clock) noexcept;
    ~Endpoint();
    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;

    // Receives everything pending, runs the timers and sends what is due. Call it at least once per tick, right after
    // send_local, and every millisecond or two while waiting for the start (the start instant is measured at poll time).
    void poll() noexcept;

    State state() const noexcept;
    Error error_code() const noexcept;
    const char* error() const noexcept; // "" when there is none

    // Start gate. The local side reports ready only after set_ready(true) (call it when the game is parked at its first
    // frontier). Once every endpoint is linked and ready, endpoint 0 announces the start.
    void set_ready(bool ready) noexcept;
    bool start_known() const noexcept;
    std::uint64_t start_time_us() const noexcept; // on the local Clock: the instant of frame 0; valid when start_known()
    std::int64_t start_late_us() const noexcept;  // > 0: the announcement arrived after the intended instant, by this much

    // The input of a local port for `frame`. Frames start at 0 and must come in order, one call per frame and port.
    // False: refused (not a local port, out of order: Error::usage; history full: Error::backpressure).
    bool send_local(unsigned port, std::uint64_t frame, const PadInput& input) noexcept;
    // The next input of a remote port, if it has arrived: frames 0, 1, 2, ... without a gap, each exactly once.
    bool next(unsigned port, std::uint64_t& frame, PadInput& input) noexcept;

    // State hash of a committed frame. Only frames that are multiples of hash_interval are exchanged, in ascending order;
    // other calls are ignored. A frame may be left out (a session that could not hash a frontier). A difference with any
    // peer fails the session with Error::desync.
    bool wants_hash(std::uint64_t frame) const noexcept;
    bool submit_hash(std::uint64_t frame, std::uint64_t hash) noexcept;

    // Says goodbye to every peer (best effort) and stops. Idempotent.
    void close() noexcept;

    bool local_port(unsigned port) const noexcept;
    bool remote_port(unsigned port) const noexcept;
    PeerStatus peer(unsigned endpoint) const noexcept;
    Counters counters() const noexcept;
    // The endpoint a failure is about (identity, version, timeout, left, desync, back-pressure, protocol); -1: none.
    int error_endpoint() const noexcept;
    // The identity digest of that endpoint's last hello, also when it differs from the local one (the caller built the
    // digest and can say which part differs). False: no hello from it yet.
    bool peer_identity(unsigned endpoint, std::array<std::uint8_t, identity_size>& out) const noexcept;
    // Nothing local is outstanding: every peer has acknowledged every input sent and holds the newest local hash. A
    // session that ends by itself waits for this before it says goodbye.
    bool flushed() const noexcept;

private:
    struct Impl;
    Impl* impl_;
};

// An IPv4 address and port, and datagrams to and from such addresses: what the lobby (sk2_net_lobby.hpp) speaks through,
// because a host does not know who will join. Unreliable, unordered, non-blocking, like Link.
struct Address {
    std::uint32_t host = 0; // a.b.c.d as (a << 24) | (b << 16) | (c << 8) | d
    std::uint16_t port = 0;
    bool operator==(const Address&) const = default;
};
class AddressLink {
public:
    virtual ~AddressLink() = default;
    virtual bool send_to(const Address& to, const std::uint8_t* data, std::size_t size) noexcept = 0;
    // > 0: size of one datagram from `from`; 0: nothing pending; < 0: transport error (treated as nothing pending).
    virtual int receive_from(Address& from, std::uint8_t* buffer, std::size_t capacity) noexcept = 0;
};

// Plain UDP over IPv4 (BSD sockets, Winsock). One non-blocking socket; peers are fixed "a.b.c.d:port" addresses, and a
// datagram is attributed to a peer only when both its source address and port match. No name resolution, no IPv6, no NAT
// traversal. The same socket serves a lobby first (AddressLink: any address) and the session after it (Link: the peers the
// lobby agreed on, set with set_peer), so the port, and a NAT mapping towards it, survive the hand-over.
class UdpLink final : public Link, public AddressLink {
public:
    UdpLink() noexcept;
    ~UdpLink() override;
    UdpLink(const UdpLink&) = delete;
    UdpLink& operator=(const UdpLink&) = delete;

    // Binds to "a.b.c.d:port" (port 0: any free port, see local_port()). False with a message on failure.
    bool open(const char* bind_address, std::string& error) noexcept;
    // The address of endpoint `index`, or of a relay server at index relay_peer. May be called again; the entry of the local
    // endpoint is never used.
    bool set_peer(unsigned index, const char* address, std::string& error) noexcept;
    void close() noexcept;
    std::uint16_t local_port() const noexcept;
    std::uint64_t foreign() const noexcept; // datagrams from addresses that are no configured peer (dropped)
    // "Port unreachable" reports skipped while receiving. Windows hands the answer to a datagram that was sent to a closed
    // port (the peer's program is not running yet, or has gone) to the next receive as an error; it is skipped and counted
    // here and never hides a datagram. Other systems do not report it on this kind of socket: 0 there.
    std::uint64_t unreachable() const noexcept;
    std::string last_stranger() const; // "a.b.c.d:port" of the last datagram counted by foreign(); empty: none
    // Waits until a datagram can be received, `timeout_ms` at most. False: the socket is not open (or the wait failed).
    // The only method that may be called while another thread uses the link: the relay's forwarding thread sleeps in it.
    bool wait_readable(unsigned timeout_ms) const noexcept;

    bool send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept override;
    int receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept override;
    bool send_to(const Address& to, const std::uint8_t* data, std::size_t size) noexcept override;
    int receive_from(Address& from, std::uint8_t* buffer, std::size_t capacity) noexcept override;

private:
    struct Impl;
    Impl* impl_;
};

// "a.b.c.d", a host name, or either with ":port" (else `default_port`), to an IPv4 address. BLOCKS while a name is looked
// up (seconds when the network is down): never call it from a thread that must not wait. False with a plain message.
bool resolve_address(const std::string& text, std::uint16_t default_port, Address& out, std::string& error);
// The IPv4 addresses of this machine's adapters (host byte order, as found), and the address of the adapter the default
// route leaves by (0: unknown). For showing a player or a server owner what this machine is called on its networks.
void local_ipv4(std::vector<std::uint32_t>& found, std::uint32_t& route);

} // namespace sk2::net
