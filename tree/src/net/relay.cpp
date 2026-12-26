// Relay through the host (include/sk2_net_relay.hpp).
#include "sk2_net_relay.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace sk2::net {
namespace {

constexpr std::array<std::uint8_t, 4> envelope_magic{'S', 'K', '2', 'R'};
constexpr std::array<std::uint8_t, 4> session_magic{'S', 'K', '2', 'N'}; // src/net/protocol.cpp: what a session datagram begins with
constexpr std::size_t queue_capacity = 512; // datagrams waiting for the Endpoint: seconds of traffic of a 4-player session

} // namespace

bool valid_routes(const Routes& routes, unsigned endpoints, bool any_pair) noexcept {
    if (endpoints < 2 || endpoints > max_endpoints || (!any_pair && routes.via[0] != 0)) return false;
    for (unsigned a = 0; a < max_endpoints; ++a) {
        if (a >= endpoints && routes.via[a] != 0) return false;
        for (unsigned b = 0; b < 8; ++b) {
            if (((routes.via[a] >> b) & 1u) == 0) continue;
            if ((b == 0 && !any_pair) || b == a || b >= endpoints || !routes.relayed(b, a)) return false;
        }
    }
    return true;
}

bool parse_routes(const std::string& text, unsigned endpoints, Routes& out, bool any_pair) noexcept {
    Routes routes;
    if (!text.empty() && text != "-") {
        std::size_t at = 0;
        for (;;) {
            if (at + 3 > text.size() || text[at] < '0' || text[at] > '9' || text[at + 1] != '-' || text[at + 2] < '0' || text[at + 2] > '9') return false;
            const unsigned a = static_cast<unsigned>(text[at] - '0'), b = static_cast<unsigned>(text[at + 2] - '0');
            if (((a == 0 || b == 0) && !any_pair) || a == b || a >= endpoints || b >= endpoints || a >= max_endpoints || b >= max_endpoints || routes.relayed(a, b)) return false;
            routes.set(a, b);
            at += 3;
            if (at == text.size()) break;
            if (text[at] != ',') return false;
            ++at;
        }
    }
    if (!valid_routes(routes, endpoints, any_pair)) return false;
    out = routes;
    return true;
}

std::string to_text(const Routes& routes, unsigned endpoints) {
    std::string text;
    for (unsigned a = 0; a < endpoints && a < max_endpoints; ++a) // a pair with endpoint 0 exists only with a relay server
        for (unsigned b = a + 1; b < endpoints && b < max_endpoints; ++b)
            if (routes.relayed(a, b)) text += (text.empty() ? "" : ",") + std::to_string(a) + "-" + std::to_string(b);
    return text.empty() ? "-" : text;
}

bool parse_endpoints(const std::string& text, std::uint8_t& mask) noexcept {
    std::uint8_t found = 0;
    for (std::size_t at = 0; at < text.size(); at += 2) {
        const char digit = text[at];
        if (digit < '0' || digit >= static_cast<char>('0' + max_endpoints)) return false;
        if (at + 1 < text.size() && (text[at + 1] != ',' || at + 2 == text.size())) return false; // something else, or a comma at the end
        const std::uint8_t bit = static_cast<std::uint8_t>(1u << (digit - '0'));
        if ((found & bit) != 0) return false; // twice
        found = static_cast<std::uint8_t>(found | bit);
    }
    mask = found;
    return true;
}

RelayLink::RelayLink(Link& inner, unsigned endpoints, unsigned self, const Routes& routes, std::uint32_t session, std::uint8_t block)
    : inner_(inner), endpoints_(endpoints), self_(self), routes_(routes), session_(session), block_(block), queue_(queue_capacity) {}

void RelayLink::set_threaded(bool threaded) noexcept {
    std::lock_guard<std::mutex> guard(mutex_);
    threaded_ = threaded;
}

RelayCounters RelayLink::counters() const noexcept {
    std::lock_guard<std::mutex> guard(mutex_);
    return counters_;
}

bool RelayLink::send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept {
    if (data == nullptr || size == 0 || size > max_datagram || peer >= endpoints_ || peer == self_) return false;
    std::lock_guard<std::mutex> guard(mutex_);
    if (routes_.relayed(self_, peer)) {
        std::uint8_t wire[max_wire];
        std::memcpy(wire, envelope_magic.data(), envelope_magic.size());
        wire[4] = static_cast<std::uint8_t>(relay_version);
        wire[5] = static_cast<std::uint8_t>(self_);
        wire[6] = static_cast<std::uint8_t>(peer);
        wire[7] = 0;
        for (unsigned byte = 0; byte < 4; ++byte) wire[8 + byte] = static_cast<std::uint8_t>(session_ >> (8 * byte));
        std::memcpy(wire + relay_overhead, data, size);
        ++counters_.wrapped;
        return inner_.send(0, wire, size + relay_overhead);
    }
    if (((block_ >> peer) & 1u) != 0) { // no path: lost, as far as the protocol can tell
        ++counters_.blocked;
        return true;
    }
    return inner_.send(peer, data, size);
}

void RelayLink::enqueue(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept {
    if (count_ == queue_.size()) {
        ++counters_.queue_dropped;
        return;
    }
    Queued& slot = queue_[(head_ + count_) % queue_.size()];
    slot.peer = peer;
    slot.size = static_cast<std::uint16_t>(size);
    std::memcpy(slot.bytes.data(), data, size);
    ++count_;
    counters_.queue_high = std::max(counters_.queue_high, static_cast<std::uint32_t>(count_));
}

void RelayLink::handle(unsigned source, const std::uint8_t* data, std::size_t size) noexcept {
    if (source >= endpoints_ || source == self_) return;
    if (size >= envelope_magic.size() && std::memcmp(data, envelope_magic.data(), envelope_magic.size()) == 0) {
        if (size < relay_overhead + session_magic.size() || size > max_wire) { ++counters_.refused; return; }
        const unsigned from = data[5], to = data[6];
        const std::uint32_t session = data[8] | (static_cast<std::uint32_t>(data[9]) << 8) | (static_cast<std::uint32_t>(data[10]) << 16) |
                                      (static_cast<std::uint32_t>(data[11]) << 24);
        const std::uint8_t* content = data + relay_overhead;
        const std::size_t content_size = size - relay_overhead;
        if (data[4] != relay_version || data[7] != 0 || session != session_ || from == 0 || to == 0 || from == to || from >= endpoints_ || to >= endpoints_ ||
            !routes_.relayed(from, to) || std::memcmp(content, session_magic.data(), session_magic.size()) != 0) {
            ++counters_.refused;
            return;
        }
        if (self_ == 0) { // the host passes it on: only for the member it came from
            if (source != from) { ++counters_.refused; return; }
            if (inner_.send(to, data, size)) {
                ++counters_.forwarded;
                counters_.forwarded_bytes += size;
            }
            return;
        }
        if (source != 0 || to != self_) { ++counters_.refused; return; } // a member takes its own, from the host only
        ++counters_.unwrapped;
        enqueue(from, content, content_size);
        return;
    }
    if (((block_ >> source) & 1u) != 0) { ++counters_.blocked; return; }
    if (routes_.relayed(self_, source)) { ++counters_.stray_direct; return; }
    if (size > max_datagram) return; // not a datagram of the session protocol
    enqueue(source, data, size);
}

bool RelayLink::take_one() noexcept {
    std::uint8_t wire[max_wire + 1]; // one more: a datagram that is too large is seen as such
    unsigned source = 0;
    const int size = inner_.receive(source, wire, sizeof wire);
    if (size <= 0) return false;
    handle(source, wire, static_cast<std::size_t>(size));
    return true;
}

void RelayLink::pump() noexcept {
    std::lock_guard<std::mutex> guard(mutex_);
    for (unsigned taken = 0; taken < 256 && take_one(); ++taken) {}
}

int RelayLink::receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept {
    if (buffer == nullptr || capacity == 0) return -1;
    std::lock_guard<std::mutex> guard(mutex_);
    // Not threaded: take from the inner link until something is for the Endpoint (bounded: the rest waits for the next call).
    for (unsigned taken = 0; count_ == 0 && !threaded_ && taken < 256; ++taken)
        if (!take_one()) break;
    if (count_ == 0) return 0;
    const Queued& slot = queue_[head_];
    const std::size_t size = std::min<std::size_t>(slot.size, capacity);
    std::memcpy(buffer, slot.bytes.data(), size);
    peer = slot.peer;
    head_ = (head_ + 1) % queue_.size();
    --count_;
    return static_cast<int>(size);
}

RelayPump::RelayPump(RelayLink& relay, UdpLink& socket, unsigned idle_ms) : relay_(relay) {
    relay_.set_threaded(true);
    thread_ = std::thread([this, &socket, idle_ms] {
        while (!stop_.load(std::memory_order_acquire)) {
            // An error (the socket is gone) must not spin: the wait then takes its time by sleeping.
            if (!socket.wait_readable(idle_ms)) std::this_thread::sleep_for(std::chrono::milliseconds(idle_ms == 0 ? 1 : idle_ms));
            wakeups_.fetch_add(1, std::memory_order_relaxed);
            relay_.pump();
        }
    });
}

RelayPump::~RelayPump() {
    stop_.store(true, std::memory_order_release);
    if (thread_.joinable()) thread_.join();
    relay_.set_threaded(false);
}

} // namespace sk2::net
