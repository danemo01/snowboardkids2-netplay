#pragma once

// Test support for the SK2 network transport: a settable clock and a perfect in-memory datagram hub. The impairment layer
// (loss, duplication, bit flips, delay with jitter and therefore reordering, outages) that wraps any Link, the in-memory
// one as well as the real UDP one, lives in include/sk2_net_impair.hpp: the session and the game use it too.

#include "sk2_net.hpp"
#include "sk2_net_impair.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <vector>

namespace sk2::net::test {

using Rng = sk2::net::Xorshift;
using sk2::net::ImpairedLink;
using sk2::net::Impairment;

// Time shared by a whole test; every endpoint may see it through its own offset (no two machines share a clock).
struct World {
    std::uint64_t now = 1'000'000;
};
class TestClock final : public Clock {
public:
    TestClock(const World& world, std::uint64_t offset) : world_(world), offset_(offset) {}
    std::uint64_t now_us() noexcept override { return world_.now + offset_; }
    std::uint64_t offset() const { return offset_; }
private:
    const World& world_;
    std::uint64_t offset_;
};

struct Datagram {
    unsigned from = 0;
    std::vector<std::uint8_t> bytes;
};

// Perfect, instant delivery between up to four endpoints. One direction of one link can be cut (`cut[from][to]`): what the
// impairment layer cannot do, since it treats everything an endpoint sends alike.
class Hub {
public:
    std::array<std::array<bool, max_endpoints>, max_endpoints> cut{};
    std::uint64_t cut_drops = 0; // datagrams that were sent into a cut direction
    void deliver(unsigned from, unsigned to, const std::uint8_t* data, std::size_t size) {
        if (to >= inbox_.size() || inbox_[to].size() >= 100'000) return;
        if (from < cut.size() && cut[from][to]) { ++cut_drops; return; }
        inbox_[to].push_back({from, std::vector<std::uint8_t>(data, data + size)});
    }
    bool take(unsigned to, Datagram& out) {
        if (inbox_[to].empty()) return false;
        out = std::move(inbox_[to].front());
        inbox_[to].pop_front();
        return true;
    }
    std::size_t pending(unsigned to) const { return inbox_[to].size(); }
private:
    std::array<std::deque<Datagram>, max_endpoints> inbox_;
};
class HubLink final : public Link {
public:
    HubLink(Hub& hub, unsigned self) : hub_(hub), self_(self) {}
    bool send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept override {
        hub_.deliver(self_, peer, data, size);
        return true;
    }
    int receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept override {
        Datagram datagram;
        if (!hub_.take(self_, datagram)) return 0;
        peer = datagram.from;
        const std::size_t size = std::min(capacity, datagram.bytes.size());
        std::copy_n(datagram.bytes.begin(), size, buffer);
        return static_cast<int>(size);
    }
private:
    Hub& hub_;
    unsigned self_;
};


} // namespace sk2::net::test
