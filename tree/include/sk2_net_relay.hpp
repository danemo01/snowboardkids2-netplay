#pragma once

// Relay through the host, under the Link seam (sk2_net.hpp).
//
// A session is a full mesh: every endpoint talks to every other one. Two members that have no network path to each other
// (the lobby found that out, sk2_net_lobby.hpp) talk through endpoint 0 instead, the host, which every member reached in
// order to join. RelayLink sits between the Endpoint and the socket link of every machine of such a session:
//   - a member sends a datagram for a relayed peer to the host, in an envelope that names sender and addressee;
//   - the host passes such an envelope on to the addressee, unchanged, and looks at nothing inside it;
//   - a member takes an envelope from the host apart and hands the datagram to its Endpoint as coming from the sender.
// The Endpoint is not changed and does not know: it addresses peers by index, and its round trips, frame advantages and
// time sync measure the relayed path like any other.
//
// Envelope (12 bytes, then the session datagram unchanged): magic "SK2R", version u8, from u8, to u8, zero u8,
// session u32 (little-endian; equal on every endpoint of one session and nowhere else).
//
// What the host passes on, and nothing else: an envelope of this version and this session, that arrived from the address of
// the member it names as sender, for another member (never the host, never the sender), on a pair that the session's routes
// say is relayed, whose content begins with the session protocol's magic and is no larger than a session datagram. One
// datagram in gives at most one datagram out, of the same size, to an address that was configured, never to one taken from
// a datagram: the host amplifies nothing and reflects nothing. A member accepts an envelope only from the host, for itself,
// from a member its routes say is relayed. Everything else is counted and dropped.
//
// Threads. All methods may be called from any thread; the inner link is only ever used inside them, one call at a time.
// Normally the Endpoint's thread is the only caller. A host that forwards must do so when a datagram arrives and not when
// its session polls next (once per tick: up to a frame late), so there a second thread calls pump() whenever the socket has
// something (RelayPump below): it forwards at once and queues what is for the host's own Endpoint, whose receive() then
// only empties that queue. The Endpoint itself is still used from one thread.
//
// Not a security boundary, like the rest of version 1: plain and unauthenticated.

#include "sk2_net.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sk2::net {

constexpr unsigned relay_version = 1; // relay_overhead (the envelope's header) and max_wire are in sk2_net.hpp

// Which pairs of endpoints talk through endpoint 0: via[a] has bit b set when a reaches b through the host.
struct Routes {
    std::array<std::uint8_t, max_endpoints> via{};
    bool relayed(unsigned a, unsigned b) const noexcept { return a < max_endpoints && b < max_endpoints && ((via[a] >> b) & 1u) != 0; }
    bool any() const noexcept { return (via[0] | via[1] | via[2] | via[3]) != 0; }
    void set(unsigned a, unsigned b) noexcept {
        via[a] = static_cast<std::uint8_t>(via[a] | (1u << b));
        via[b] = static_cast<std::uint8_t>(via[b] | (1u << a));
    }
    bool operator==(const Routes&) const = default;
};
// Symmetric; nothing with itself or beyond `endpoints`; nothing with endpoint 0 either, unless `any_pair`: with a relay
// SERVER (sk2_net_room.hpp) any pair may be relayed, the host's too, and then "through the host" reads "through the server".
bool valid_routes(const Routes& routes, unsigned endpoints, bool any_pair = false) noexcept;
// "1-2,1-3": the relayed pairs. "" and "-": none. False: not that form, or not valid for `endpoints` (and `any_pair`).
bool parse_routes(const std::string& text, unsigned endpoints, Routes& out, bool any_pair = false) noexcept;
std::string to_text(const Routes& routes, unsigned endpoints); // the same form, pairs ascending; "-" for none
// "2" or "1,3": endpoint indices 0..3, each once, as a bit mask (the test block of RelayLink and of the lobby). "": none.
bool parse_endpoints(const std::string& text, std::uint8_t& mask) noexcept;

struct RelayCounters {
    std::uint64_t wrapped = 0;       // datagrams this endpoint sent in an envelope
    std::uint64_t unwrapped = 0;     // envelopes accepted for this endpoint
    std::uint64_t forwarded = 0, forwarded_bytes = 0; // host: envelopes passed on
    std::uint64_t refused = 0;       // envelopes that broke one of the rules above
    std::uint64_t stray_direct = 0;  // plain datagrams from a peer whose route is the host
    std::uint64_t blocked = 0;       // test block: plain datagrams not sent, or not taken
    std::uint64_t queue_dropped = 0; // the Endpoint did not empty the queue in time
    std::uint32_t queue_high = 0;    // most datagrams waiting for the Endpoint at once
};

class RelayLink final : public Link {
public:
    // `block` is a test hook: bit k set means that no plain datagram is sent to endpoint k or taken from it, as if there
    // were no network path between the two machines (what is relayed is not touched).
    RelayLink(Link& inner, unsigned endpoints, unsigned self, const Routes& routes, std::uint32_t session, std::uint8_t block = 0);

    bool send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept override;
    int receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept override;

    // Takes everything the inner link has: forwards (host), queues what is for the Endpoint.
    void pump() noexcept;
    // True: receive() only empties the queue and somebody else calls pump() (RelayPump). False (default): receive() pumps.
    void set_threaded(bool threaded) noexcept;
    RelayCounters counters() const noexcept;
    // Runs `call` while nothing else uses the inner link: for reading the inner link's own counters.
    template <class Call> void locked(Call&& call) {
        std::lock_guard<std::mutex> guard(mutex_);
        call();
    }

private:
    struct Queued {
        unsigned peer = 0;
        std::uint16_t size = 0;
        std::array<std::uint8_t, max_datagram> bytes;
    };
    void handle(unsigned source, const std::uint8_t* data, std::size_t size) noexcept;
    void enqueue(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept;
    bool take_one() noexcept; // one datagram from the inner link through handle(); false: nothing there

    Link& inner_;
    const unsigned endpoints_, self_;
    const Routes routes_;
    const std::uint32_t session_;
    const std::uint8_t block_;
    mutable std::mutex mutex_;
    bool threaded_ = false;
    std::vector<Queued> queue_; // a ring
    std::size_t head_ = 0, count_ = 0;
    RelayCounters counters_;
};

class UdpLink;
// The host's forwarding thread: waits on the socket and calls relay.pump() as soon as something has arrived (and every
// `idle_ms` at least, for an inner link that holds datagrams back by itself). Stops and joins in its destructor, which
// must run before the socket is closed.
class RelayPump {
public:
    RelayPump(RelayLink& relay, UdpLink& socket, unsigned idle_ms);
    ~RelayPump();
    RelayPump(const RelayPump&) = delete;
    RelayPump& operator=(const RelayPump&) = delete;
    std::uint64_t wakeups() const noexcept { return wakeups_.load(std::memory_order_relaxed); }

private:
    RelayLink& relay_;
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> wakeups_{0};
    std::thread thread_;
};

} // namespace sk2::net
