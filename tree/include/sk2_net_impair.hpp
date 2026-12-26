#pragma once

// A bad network in front of any sk2::net::Link: loss, duplication, bit flips, delay with jitter (and therefore reordering),
// outages. It impairs what its owner SENDS; wrap every endpoint's link to impair every direction. Everything is driven by a
// seeded generator, so a run is reproducible. Used by the transport's tests, by the session fixtures, and by the game for
// SK2_ROLLBACK_NET_IMPAIR (trying a session under a bad network on one machine or a LAN). Header-only; no effect on the wire
// format: the other side cannot tell an impaired link from a bad network.

#include "sk2_net.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace sk2::net {

struct Xorshift { // xorshift64*
    std::uint64_t state;
    explicit Xorshift(std::uint64_t seed) : state(seed * 0x9E3779B97F4A7C15ull + 0x1234567ull) { if (state == 0) state = 1; }
    std::uint64_t next() {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        return state * 0x2545F4914F6CDD1Dull;
    }
    std::uint32_t below(std::uint32_t bound) { return bound == 0 ? 0 : static_cast<std::uint32_t>((next() >> 16) % bound); }
    bool chance(double probability) { return static_cast<double>(next() >> 11) / 9007199254740992.0 < probability; }
};

struct Impairment {
    double loss = 0, duplicate = 0, corrupt = 0;       // probabilities per datagram
    std::uint64_t delay_us = 0, jitter_us = 0;         // delivery after delay + [0, jitter]
    std::uint64_t outage_from = 0, outage_until = 0;   // on the impairment clock: everything sent in between is lost
    bool blackhole = false;                            // everything is lost
};

class ImpairedLink final : public Link {
public:
    ImpairedLink(Link& inner, Clock& clock, const Impairment& impairment, std::uint64_t seed)
        : inner_(inner), clock_(clock), impairment_(impairment), rng_(seed) {}
    Impairment& impairment() { return impairment_; }
    std::uint64_t sent = 0, lost = 0, duplicated = 0, corrupted = 0;

    bool send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept override {
        const std::uint64_t now = clock_.now_us();
        ++sent;
        if (impairment_.blackhole || (now >= impairment_.outage_from && now < impairment_.outage_until) || rng_.chance(impairment_.loss)) {
            ++lost;
            return true;
        }
        const unsigned copies = rng_.chance(impairment_.duplicate) ? 2 : 1;
        duplicated += copies - 1;
        for (unsigned copy = 0; copy < copies; ++copy) {
            Pending pending{now + impairment_.delay_us + rng_.below(static_cast<std::uint32_t>(impairment_.jitter_us) + 1), serial_++, peer,
                            std::vector<std::uint8_t>(data, data + size)};
            if (rng_.chance(impairment_.corrupt) && size != 0) {
                pending.bytes[rng_.below(static_cast<std::uint32_t>(size))] ^= static_cast<std::uint8_t>(1u << rng_.below(8));
                ++corrupted;
            }
            if (pending_.size() < 100'000) pending_.push_back(std::move(pending));
        }
        pump();
        return true;
    }
    int receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept override {
        pump();
        return inner_.receive(peer, buffer, capacity);
    }
    // Hands every datagram whose time has come to the wrapped link, in order of due time.
    void pump() noexcept {
        const std::uint64_t now = clock_.now_us();
        std::stable_sort(pending_.begin(), pending_.end(), [](const Pending& a, const Pending& b) { return a.due != b.due ? a.due < b.due : a.serial < b.serial; });
        std::size_t done = 0;
        while (done < pending_.size() && pending_[done].due <= now) {
            inner_.send(pending_[done].peer, pending_[done].bytes.data(), pending_[done].bytes.size());
            ++done;
        }
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(done));
    }
    // Hands over everything that is still held back, now: the owner is about to stop polling (its session ended), and what
    // it said last (a goodbye, the reason of a failure) must not die in this layer's queue.
    void flush() noexcept {
        std::stable_sort(pending_.begin(), pending_.end(), [](const Pending& a, const Pending& b) { return a.due != b.due ? a.due < b.due : a.serial < b.serial; });
        for (const auto& pending : pending_) inner_.send(pending.peer, pending.bytes.data(), pending.bytes.size());
        pending_.clear();
    }

private:
    struct Pending {
        std::uint64_t due, serial;
        unsigned peer;
        std::vector<std::uint8_t> bytes;
    };
    Link& inner_;
    Clock& clock_;
    Impairment impairment_;
    Xorshift rng_;
    std::uint64_t serial_ = 0;
    std::vector<Pending> pending_;
};

} // namespace sk2::net
