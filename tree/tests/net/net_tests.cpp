// SK2 network transport: the wire codec and the endpoint state machine, driven by a fake clock over an in-memory network
// with seeded impairments (tests/net/sim.hpp). No socket and no real time: every run is reproducible. The UDP link has
// its own executable (udp_tests.cpp).
//
// Each simulated machine behaves like the session will: one tick every 33.333 ms from the agreed start, send_local for
// its ports, poll, drain next() for the other ports (checking order, completeness and content), and submit the hash of
// every committed frame.
#include "protocol.hpp"
#include "sim.hpp"
#include "sk2_net.hpp"
#include "sk2_net_relay.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

void lobby_group(); // lobby_tests.cpp: the netplay lobby on a simulated network of addresses

namespace {
using namespace sk2::net;
using namespace sk2::net::test;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

std::uint64_t mix(std::uint64_t x) { // splitmix64
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}
// What every machine would compute for itself: the input of a port at a frame, and the state hash of a frame.
PadInput input_of(unsigned port, std::uint64_t frame) {
    const std::uint64_t h = mix(frame * 8 + port + 1);
    return {static_cast<std::uint16_t>(h), static_cast<std::int8_t>(h >> 16), static_cast<std::int8_t>(h >> 24)};
}
std::uint64_t hash_of(std::uint64_t frame) { return mix(frame + 0x5EED0000ull); }

constexpr std::uint64_t period = 33'333; // one tick at 30 Hz, microseconds

struct Topology {
    const char* name;
    unsigned endpoints;
    std::array<std::int8_t, port_count> owner;
};
const Topology two{"2 machines", 2, {0, 1, no_owner, no_owner}};
const Topology three{"3 machines", 3, {0, 1, 2, no_owner}};
const Topology four{"4 machines", 4, {0, 1, 2, 3}};
const Topology couch{"2 machines x 2 players", 2, {0, 0, 1, 1}};
const Topology mixed{"3 machines, one with 2 players", 3, {0, 1, 1, 2}};

struct Node {
    Node(unsigned i, const World& world, Hub& hub, Clock& net_clock, const Impairment& impairment, std::uint64_t seed)
        : index(i), clock(world, i * 7'000'000'123ull + 5), hub_link(hub, i), link(hub_link, net_clock, impairment, seed * 16 + i) {}
    unsigned index;
    TestClock clock;      // every machine has its own clock origin
    HubLink hub_link;
    ImpairedLink link;
    Config config;
    std::unique_ptr<Endpoint> endpoint;
    std::uint64_t tick = 0;                       // frames sent of the local ports
    std::array<std::uint64_t, port_count> expect{}; // next frame expected from next() per port
    std::int64_t max_lag = -1000, late_lag = -1000; // local head minus delivered frame, at delivery
    std::uint64_t hash_next = 0, bad_hash_from = UINT64_MAX, no_hash_from = UINT64_MAX, ready_at = 0;
    bool ready_set = false, ticking = true, draining = true, send_refused = false;
    bool hash_skip = false;         // this machine leaves out every other state hash (frontiers it could not hash)
    std::uint64_t tick_us = period; // this machine's tick length (a machine whose clock runs fast has a shorter one)
    std::uint64_t awake_at = 0;     // the program is started only then; datagrams sent to it before wait in its socket
    std::uint64_t phase_us = 0;     // every tick of this machine starts this much after the agreed instant
    std::unique_ptr<RelayLink> relay;                    // a session with routes: between the endpoint and the impaired link
    std::array<std::int64_t, port_count> port_lag{-1000, -1000, -1000, -1000}; // max_lag per remote port
    bool poll_at_ticks = false;     // once started, the endpoint is polled only when a local tick is due, as a game does
};

struct Sim {
    World world;
    Hub hub;
    TestClock net_clock{world, 0};
    Topology topology;
    unsigned ticks;
    std::uint64_t seed;
    std::uint64_t late_from = UINT64_MAX;
    std::string violation;
    std::vector<std::unique_ptr<Node>> nodes;

    // `routes`: the pairs that talk through endpoint 0. Their direct paths are cut in the hub, both ways: they do not exist.
    Sim(const Topology& t, const Impairment& impairment, std::uint64_t seed_, unsigned ticks_,
        const std::function<void(Config&, unsigned)>& tweak = {}, const Routes* routes = nullptr, bool cut_relayed = true)
        : topology(t), ticks(ticks_), seed(seed_) {
        if (routes != nullptr && cut_relayed)
            for (unsigned a = 0; a < t.endpoints; ++a)
                for (unsigned b = 0; b < t.endpoints; ++b) hub.cut[a][b] = routes->relayed(a, b);
        for (unsigned i = 0; i < t.endpoints; ++i) {
            nodes.push_back(std::make_unique<Node>(i, world, hub, net_clock, impairment, seed));
            Node& n = *nodes.back();
            n.config.endpoints = t.endpoints;
            n.config.self = i;
            n.config.port_owner = t.owner;
            for (unsigned b = 0; b < identity_size; ++b) n.config.identity[b] = static_cast<std::uint8_t>(mix(seed + b));
            n.config.nonce = static_cast<std::uint32_t>(mix(seed * 31 + i) | 1);
            n.ready_at = world.now + 20'000 * (i + 1); // the machines become ready one after the other
            if (tweak) tweak(n.config, i);
            if (routes != nullptr) n.relay = std::make_unique<RelayLink>(n.link, t.endpoints, i, *routes, static_cast<std::uint32_t>(mix(seed * 77) | 1));
            n.endpoint = n.relay ? std::make_unique<Endpoint>(n.config, *n.relay, n.clock) : std::make_unique<Endpoint>(n.config, n.link, n.clock);
        }
    }
    void drive(Node& n) {
        if (world.now < n.awake_at) return;
        Endpoint& ep = *n.endpoint;
        ep.poll();
        if (!n.ready_set && world.now >= n.ready_at) {
            ep.set_ready(true);
            n.ready_set = true;
        }
        const bool alive = ep.state() != State::failed && ep.state() != State::closed;
        if (alive && ep.start_known() && n.ticking) {
            const std::uint64_t now = n.clock.now_us();
            bool sent = false;
            while (n.tick < ticks && now >= ep.start_time_us() + n.phase_us + n.tick * n.tick_us) {
                bool ok = true;
                for (unsigned port = 0; port < port_count; ++port)
                    if (ep.local_port(port)) ok = ep.send_local(port, n.tick, input_of(port, n.tick)) && ok;
                if (!ok) { n.send_refused = true; break; }
                ++n.tick;
                sent = true;
            }
            if (sent) ep.poll();
        }
        for (unsigned port = 0; port < port_count && n.draining; ++port) {
            std::uint64_t frame = 0;
            PadInput input;
            while (ep.remote_port(port) && ep.next(port, frame, input)) {
                if (frame != n.expect[port] && violation.empty())
                    violation = "machine " + std::to_string(n.index) + " port " + std::to_string(port) + ": got frame " + std::to_string(frame) +
                                ", expected " + std::to_string(n.expect[port]);
                if (!(input == input_of(port, frame)) && violation.empty())
                    violation = "machine " + std::to_string(n.index) + " port " + std::to_string(port) + " frame " + std::to_string(frame) + ": wrong input";
                const std::int64_t lag = static_cast<std::int64_t>(n.tick) - 1 - static_cast<std::int64_t>(frame);
                n.max_lag = std::max(n.max_lag, lag);
                n.port_lag[port] = std::max(n.port_lag[port], lag);
                if (world.now >= late_from) n.late_lag = std::max(n.late_lag, lag);
                n.expect[port] = frame + 1;
            }
        }
        // The session commits a frame once it has every port's input, and hashes the state after it.
        std::uint64_t committed = n.tick;
        for (unsigned port = 0; port < port_count; ++port)
            if (ep.remote_port(port)) committed = std::min(committed, n.expect[port]);
        for (; n.hash_next < committed; ++n.hash_next)
            if (n.hash_next < n.no_hash_from && !(n.hash_skip && (n.hash_next / 30) % 2 == 1) && ep.wants_hash(n.hash_next))
                ep.submit_hash(n.hash_next, hash_of(n.hash_next) ^ (n.hash_next >= n.bad_hash_from ? 1 : 0));
    }
    // The host's forwarding thread (RelayPump), as the simulation has it: its relay is pumped every millisecond, whenever
    // the host's own endpoint is polled.
    bool pump_host = false;
    void step() {
        world.now += 1000;
        if (pump_host && nodes[0]->relay) nodes[0]->relay->pump();
        for (auto& n : nodes) {
            // poll_at_ticks: from its first tick to its last, this machine looks at its link only when a tick is due.
            const Endpoint& ep = *n->endpoint;
            const bool tick_due = n->tick < ticks && ep.start_known() && n->clock.now_us() >= ep.start_time_us() + n->phase_us + n->tick * n->tick_us;
            if (n->poll_at_ticks && n->tick > 0 && n->tick < ticks && !tick_due) continue;
            drive(*n);
        }
    }
    bool run(const std::function<bool()>& done, std::uint64_t max_us) {
        const std::uint64_t deadline = world.now + max_us;
        while (!done()) {
            if (world.now >= deadline) return false;
            step();
        }
        return true;
    }
    void run_for(std::uint64_t us) { run([] { return false; }, us); }
    bool all_started() const {
        for (const auto& n : nodes) if (!n->endpoint->start_known()) return false;
        return true;
    }
    bool delivered() const {
        for (const auto& n : nodes) {
            if (n->tick != ticks) return false;
            for (unsigned port = 0; port < port_count; ++port)
                if (n->endpoint->remote_port(port) && n->expect[port] != ticks) return false;
        }
        return true;
    }
    bool all_failed() const {
        for (const auto& n : nodes) if (n->endpoint->state() != State::failed) return false;
        return true;
    }
    std::string failures() const {
        std::string text;
        for (const auto& n : nodes)
            if (n->endpoint->state() == State::failed) text += "machine " + std::to_string(n->index) + ": " + n->endpoint->error() + "; ";
        return text;
    }
    std::uint64_t start_world(const Node& n) const { return n.endpoint->start_time_us() - n.clock.offset(); }
};

// ---- codec -----------------------------------------------------------------------------------------------------------
std::uint32_t reference_crc(const std::uint8_t* data, std::size_t size) { // bit by bit, independent of the library's table
    std::uint32_t value = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        value ^= data[i];
        for (int bit = 0; bit < 8; ++bit) value = (value & 1) ? (value >> 1) ^ 0xEDB88320u : value >> 1;
    }
    return ~value;
}
void reseal(std::vector<std::uint8_t>& bytes) {
    const std::uint32_t check = reference_crc(bytes.data(), bytes.size() - 4);
    for (unsigned i = 0; i < 4; ++i) bytes[bytes.size() - 4 + i] = static_cast<std::uint8_t>(check >> (8 * i));
}
wire::Message random_message(Rng& rng, wire::Type type) {
    wire::Message m;
    m.header.type = type;
    m.header.from = static_cast<std::uint8_t>(rng.below(4));
    do m.header.to = static_cast<std::uint8_t>(rng.below(4)); while (m.header.to == m.header.from);
    m.header.from_epoch = static_cast<std::uint32_t>(rng.next()) | 1;
    m.header.to_epoch = static_cast<std::uint32_t>(rng.next()) | 1;
    switch (type) {
        case wire::Type::hello:
            m.hello.endpoints = 4;
            m.hello.hash_interval = static_cast<std::uint8_t>(1 + rng.below(255));
            m.hello.state = static_cast<std::uint8_t>(rng.below(3));
            m.hello.seen_mask = static_cast<std::uint8_t>(rng.below(16) | (1u << m.header.from));
            for (auto& owner : m.hello.port_owner) owner = rng.below(5) == 4 ? 0xFF : static_cast<std::uint8_t>(rng.below(4));
            for (auto& byte : m.hello.identity) byte = static_cast<std::uint8_t>(rng.next());
            m.hello.stamp = static_cast<std::uint32_t>(rng.next());
            m.hello.echo_stamp = static_cast<std::uint32_t>(rng.next());
            m.hello.echo_hold = static_cast<std::uint32_t>(rng.next());
            if (rng.below(4) == 0) m.header.to_epoch = 0;
            break;
        case wire::Type::start:
            m.header.from = 0;
            m.header.to = static_cast<std::uint8_t>(1 + rng.below(3));
            m.start.remaining_us = static_cast<std::int32_t>(rng.next());
            break;
        case wire::Type::input: {
            m.input.ack_count = static_cast<std::uint8_t>(rng.below(5));
            m.input.block_count = static_cast<std::uint8_t>(rng.below(9));
            if (m.input.ack_count + m.input.block_count == 0) m.input.ack_count = 1;
            std::array<std::uint8_t, 4> ports{0, 1, 2, 3};
            for (unsigned i = 3; i > 0; --i) std::swap(ports[i], ports[rng.below(i + 1)]);
            for (unsigned i = 0; i < m.input.ack_count; ++i) m.input.acks[i] = {ports[i], static_cast<std::uint32_t>(rng.next())};
            for (unsigned i = 0; i < m.input.block_count; ++i) {
                wire::Block& block = m.input.blocks[i];
                block.port = static_cast<std::uint8_t>(rng.below(4));
                block.count = static_cast<std::uint8_t>(1 + rng.below(32));
                block.first = static_cast<std::uint32_t>(rng.next() % (0xFFFFFFFFull - 32));
                for (unsigned n = 0; n < block.count; ++n)
                    block.inputs[n] = {static_cast<std::uint16_t>(rng.next()), static_cast<std::int8_t>(rng.next()), static_cast<std::int8_t>(rng.next())};
            }
            break;
        }
        case wire::Type::report:
            m.report = {static_cast<std::uint32_t>(rng.next()), static_cast<std::uint32_t>(rng.next()), static_cast<std::uint32_t>(rng.next()),
                        static_cast<std::uint32_t>(rng.next()), static_cast<std::int32_t>(rng.next()), static_cast<std::int32_t>(rng.next()),
                        static_cast<std::uint32_t>(rng.next())};
            break;
        case wire::Type::hash: {
            m.hash.count = static_cast<std::uint8_t>(1 + rng.below(8));
            std::uint32_t frame = rng.below(1000);
            for (unsigned i = 0; i < m.hash.count; ++i) {
                m.hash.entries[i] = {frame, rng.next()};
                frame += 1 + rng.below(1000);
            }
            break;
        }
        case wire::Type::bye:
            m.bye.reason = static_cast<std::uint8_t>(rng.below(2));
            if (m.bye.reason == 1) {
                m.bye.error = static_cast<std::uint8_t>(rng.below(10));
                m.bye.frame = static_cast<std::uint32_t>(rng.next());
            }
            break;
    }
    return m;
}
std::vector<std::uint8_t> encoded(const wire::Message& m) {
    std::uint8_t buffer[max_datagram];
    const std::size_t size = wire::encode(m, buffer, sizeof buffer);
    return std::vector<std::uint8_t>(buffer, buffer + size);
}
wire::Parse parse(const std::vector<std::uint8_t>& bytes, wire::Message& out) { return wire::decode(bytes.data(), bytes.size(), out); }
wire::Parse parse(const std::vector<std::uint8_t>& bytes) { wire::Message out; return parse(bytes, out); }

void codec() {
    Rng rng(7);
    const wire::Type types[] = {wire::Type::hello, wire::Type::start, wire::Type::input, wire::Type::report, wire::Type::hash, wire::Type::bye};
    std::size_t largest = 0;
    for (int round = 0; round < 3000; ++round) {
        const wire::Type type = types[round % 6];
        const wire::Message m = random_message(rng, type);
        const auto bytes = encoded(m);
        require(!bytes.empty(), "a valid message was not encoded (type " + std::to_string(static_cast<int>(type)) + ")");
        largest = std::max(largest, bytes.size());
        // Sizes as specified.
        std::size_t expected = 0;
        switch (type) {
            case wire::Type::hello: expected = 72; break;
            case wire::Type::start: expected = 24; break;
            case wire::Type::report: expected = 48; break;
            case wire::Type::bye: expected = 28; break;
            case wire::Type::hash: expected = 24 + 12u * m.hash.count; break;
            case wire::Type::input:
                expected = 24 + 5u * m.input.ack_count;
                for (unsigned i = 0; i < m.input.block_count; ++i) expected += 6 + 4u * m.input.blocks[i].count;
                break;
        }
        require(bytes.size() == expected, "encoded size " + std::to_string(bytes.size()) + " differs from the specification " + std::to_string(expected));
        require(std::memcmp(bytes.data(), "SK2N", 4) == 0 && bytes[4] == 2 && bytes[5] == static_cast<std::uint8_t>(type), "header bytes");
        // The trailer is the CRC-32 of everything before it, computed here independently.
        const std::uint32_t check = reference_crc(bytes.data(), bytes.size() - 4);
        for (unsigned i = 0; i < 4; ++i) require(bytes[bytes.size() - 4 + i] == static_cast<std::uint8_t>(check >> (8 * i)), "trailer is not the CRC-32");
        // Round trip: decode gives a message that encodes to the same bytes.
        wire::Message back;
        require(parse(bytes, back) == wire::Parse::ok, "an encoded message did not decode");
        require(encoded(back) == bytes, "decode then encode changed the bytes");
        require(back.header.from == m.header.from && back.header.to == m.header.to && back.header.from_epoch == m.header.from_epoch &&
                back.header.to_epoch == m.header.to_epoch, "header fields changed in the round trip");
        // A buffer one byte too small is refused.
        std::uint8_t small[max_datagram];
        require(wire::encode(m, small, bytes.size() - 1) == 0, "encode wrote into a buffer that is too small");
        // Every truncation and every extension is rejected.
        if (round < 600) {
            for (std::size_t size = 0; size < bytes.size(); ++size)
                require(wire::decode(bytes.data(), size, back) != wire::Parse::ok, "a truncated datagram decoded");
            auto longer = bytes;
            for (int extra = 0; extra < 5; ++extra) {
                longer.push_back(static_cast<std::uint8_t>(rng.next()));
                require(parse(longer) != wire::Parse::ok, "an extended datagram decoded");
            }
        }
        // Every single-bit error is caught.
        if (round < 300) {
            for (std::size_t bit = 0; bit < bytes.size() * 8; ++bit) {
                auto flipped = bytes;
                flipped[bit / 8] ^= static_cast<std::uint8_t>(1u << (bit % 8));
                require(parse(flipped) != wire::Parse::ok, "a datagram with one flipped bit decoded");
            }
        }
    }
    require(largest <= max_datagram, "a datagram exceeds max_datagram");

    // Structural rules, each broken in an otherwise valid datagram whose trailer is made right again.
    struct Patch { wire::Type type; std::size_t offset; std::uint8_t value; const char* what; };
    const Patch patches[] = {
        {wire::Type::report, 5, 0, "type 0"}, {wire::Type::report, 5, 7, "type 7"}, {wire::Type::report, 6, 4, "from 4"},
        {wire::Type::report, 7, 9, "to 9"}, {wire::Type::hello, 16, 1, "one endpoint"}, {wire::Type::hello, 16, 5, "five endpoints"},
        {wire::Type::hello, 17, 0, "hash interval 0"}, {wire::Type::hello, 18, 3, "state 3"}, {wire::Type::hello, 19, 0, "empty seen mask"},
        {wire::Type::hello, 19, 0x1F, "seen mask beyond the endpoints"}, {wire::Type::hello, 20, 4, "port owner 4"},
        {wire::Type::start, 6, 1, "start not from endpoint 0"}, {wire::Type::input, 18, 1, "reserved byte"},
        {wire::Type::hash, 16, 0, "no hash"}, {wire::Type::hash, 16, 9, "nine hashes"}, {wire::Type::hash, 17, 1, "reserved byte"},
        {wire::Type::bye, 16, 2, "reason 2"}, {wire::Type::bye, 18, 1, "reserved byte"},
    };
    for (const auto& patch : patches) {
        wire::Message m = random_message(rng, patch.type);
        m.header.from = patch.type == wire::Type::start ? 0 : 1; // fixed addresses, so that only the patched byte is wrong
        m.header.to = 2;
        if (patch.type == wire::Type::hello) {
            m.hello.endpoints = 4;
            m.hello.seen_mask = 0x0F;
        }
        auto bytes = encoded(m);
        bytes[patch.offset] = patch.value;
        reseal(bytes);
        require(parse(bytes) == wire::Parse::malformed, std::string("accepted: ") + patch.what);
    }
    { // from == to; from_epoch 0; to_epoch 0 outside a hello
        wire::Message m = random_message(rng, wire::Type::report);
        auto bytes = encoded(m);
        bytes[7] = bytes[6];
        reseal(bytes);
        require(parse(bytes) == wire::Parse::malformed, "accepted: from == to");
        bytes = encoded(m);
        std::memset(&bytes[8], 0, 4);
        reseal(bytes);
        require(parse(bytes) == wire::Parse::malformed, "accepted: from_epoch 0");
        bytes = encoded(m);
        std::memset(&bytes[12], 0, 4);
        reseal(bytes);
        require(parse(bytes) == wire::Parse::malformed, "accepted: to_epoch 0 in a report");
    }
    { // input: duplicate acknowledged port, empty block, oversized block, frame overflow, nothing at all, and what encode refuses
        wire::Message m;
        m.header.type = wire::Type::input;
        m.header.from = 0; m.header.to = 1; m.header.from_epoch = 5; m.header.to_epoch = 6;
        m.input.ack_count = 2;
        m.input.acks[0] = {1, 10};
        m.input.acks[1] = {2, 20};
        m.input.block_count = 1;
        m.input.blocks[0].port = 0;
        m.input.blocks[0].count = 2;
        m.input.blocks[0].first = 100;
        auto good = encoded(m);
        require(parse(good) == wire::Parse::ok, "the hand-made input datagram is not valid");
        auto bytes = good;
        bytes[25] = 1; // second acknowledgement names port 1 again
        reseal(bytes);
        require(parse(bytes) == wire::Parse::malformed, "accepted: a port acknowledged twice");
        bytes = good;
        bytes[31] = 0; // the block's count: no frames, and none in the datagram
        bytes.resize(bytes.size() - 8);
        reseal(bytes);
        require(parse(bytes) == wire::Parse::malformed, "accepted: a block without frames");
        bytes = good;
        bytes[31] = 33; // more frames than a block may carry (and than the datagram holds)
        reseal(bytes);
        require(parse(bytes) == wire::Parse::malformed, "accepted: a block of 33 frames");
        bytes = good;
        std::memset(&bytes[32], 0xFF, 4); // first = 0xFFFFFFFF with two frames
        reseal(bytes);
        require(parse(bytes) == wire::Parse::malformed, "accepted: frame numbers beyond 32 bits");
        bytes = good;
        bytes[16] = 0; bytes[17] = 0;
        bytes.resize(20 + 4);
        reseal(bytes);
        require(parse(bytes) == wire::Parse::malformed, "accepted: an input datagram with nothing in it");
        wire::Message bad = m;
        bad.input.blocks[0].count = 0;
        require(encoded(bad).empty(), "encode produced a block without frames");
        bad = m;
        bad.input.acks[1].port = 1;
        require(encoded(bad).empty(), "encode produced a port acknowledged twice");
        bad = m;
        bad.header.to = 0;
        require(encoded(bad).empty(), "encode produced from == to");
        wire::Message hash = random_message(rng, wire::Type::hash);
        hash.hash.count = 2;
        hash.hash.entries[1].frame = hash.hash.entries[0].frame;
        require(encoded(hash).empty(), "encode produced hashes that do not ascend");
    }
    { // another version is recognised as such, with the header readable; a damaged version byte is not
        auto bytes = encoded(random_message(rng, wire::Type::hello));
        auto damaged = bytes;
        const auto other_version = static_cast<std::uint8_t>(protocol_version + 1);
        damaged[4] = other_version;
        require(parse(damaged) == wire::Parse::malformed, "a datagram with a damaged version byte was taken for another version");
        bytes[4] = other_version;
        reseal(bytes);
        wire::Message out;
        require(parse(bytes, out) == wire::Parse::version && out.header.version == other_version && out.header.type == wire::Type::hello, "another version was not recognised");
        bytes[0] = 'X';
        reseal(bytes);
        require(parse(bytes) == wire::Parse::foreign, "another magic was not foreign");
        require(wire::decode(bytes.data(), 19, out) == wire::Parse::foreign && wire::decode(nullptr, 0, out) == wire::Parse::foreign, "a short datagram was not foreign");
        std::vector<std::uint8_t> huge(max_datagram + 1, 0);
        std::memcpy(huge.data(), "SK2N", 4);
        require(parse(huge) == wire::Parse::malformed, "an oversized datagram was accepted");
    }
    // Arbitrary bytes: whatever decodes is canonical (it encodes back to exactly the bytes that came in).
    unsigned decoded = 0;
    for (int round = 0; round < 60000; ++round) {
        std::vector<std::uint8_t> bytes(rng.below(160));
        for (auto& byte : bytes) byte = static_cast<std::uint8_t>(rng.next());
        if (bytes.size() >= 20 && round % 2 == 0) {
            std::memcpy(bytes.data(), "SK2N", 4);
            bytes[4] = static_cast<std::uint8_t>(protocol_version);
            bytes[5] = static_cast<std::uint8_t>(1 + rng.below(6));
            bytes[6] = static_cast<std::uint8_t>(rng.below(4));
            bytes[7] = static_cast<std::uint8_t>(rng.below(4));
            if (round % 4 == 0) bytes.resize(std::max<std::size_t>(bytes.size(), 48)); // long enough for the fixed-size types
            reseal(bytes);
        }
        wire::Message out;
        if (parse(bytes, out) == wire::Parse::ok) {
            ++decoded;
            require(encoded(out) == bytes, "arbitrary bytes decoded to a message that is not canonical");
        }
    }
    require(decoded > 100, "the arbitrary-bytes check never produced a valid datagram; it tests nothing");
}

// ---- sessions over an impaired network -----------------------------------------------------------------------------------
struct Profile {
    const char* name;
    Impairment impairment;
    unsigned outage_at_tick = 0, outage_ticks = 0; // a complete blackout of every link
    std::int64_t lag_bound = 0;                    // frames: local head minus delivered frame, whole run
    std::int64_t late_lag_bound = 0;               // the same, from one second after the outage (or two after the start)
};
struct Outcome {
    std::int64_t max_lag = 0, late_lag = 0;
    std::uint64_t start_skew_us = 0, repair_blocks = 0, repair_frames = 0, duplicates = 0, frames_new = 0, frames_sent = 0, rejected = 0, lost = 0;
    double bytes_per_s = 0, datagrams_per_s = 0; // one direction of one link, the busiest
    double seconds = 0;
    // A session with routes: the worst lag of a port whose owner is reached directly / through the host, and the host's work.
    std::int64_t direct_lag = -1000, relayed_lag = -1000;
    std::uint64_t forwarded = 0, wrapped = 0, unwrapped = 0, relay_refused = 0;
};

// `routes`: the session's relayed pairs (their direct paths do not exist); the host forwards as its thread would.
Outcome scenario(const Topology& topology, const Profile& profile, unsigned ticks, std::uint64_t seed, const Routes* routes = nullptr) {
    const std::string label = std::string(topology.name) + (routes ? ", via host " + to_text(*routes, topology.endpoints) : std::string()) + ", " + profile.name +
                              ", seed " + std::to_string(seed);
    Sim sim(topology, profile.impairment, seed, ticks, {}, routes);
    if (routes != nullptr) {
        sim.pump_host = true;
        sim.nodes[0]->relay->set_threaded(true);
    }
    require(sim.run([&] { return sim.all_started(); }, 60'000'000), label + ": no start within 60 s: " + sim.failures());
    Outcome outcome;
    // The start instant on a common time line: every machine within the path jitter of every other.
    std::uint64_t first = UINT64_MAX, last = 0;
    for (const auto& n : sim.nodes) {
        first = std::min(first, sim.start_world(*n));
        last = std::max(last, sim.start_world(*n));
        require(n->endpoint->start_late_us() == 0, label + ": a start announcement arrived after its instant");
    }
    outcome.start_skew_us = last - first;
    require(outcome.start_skew_us <= profile.impairment.jitter_us + 3000, label + ": start instants differ by " + std::to_string(outcome.start_skew_us) + " us");
    require(first > sim.world.now, label + ": the start instant is not in the future when it becomes known");
    const std::uint64_t outage_from = last + profile.outage_at_tick * period, outage_until = outage_from + profile.outage_ticks * period;
    if (profile.outage_ticks != 0)
        for (auto& n : sim.nodes) {
            n->link.impairment().outage_from = outage_from;
            n->link.impairment().outage_until = outage_until;
        }
    sim.late_from = profile.outage_ticks != 0 ? outage_until + 1'000'000 : last + 2'000'000;
    const bool done = sim.run([&] { return sim.delivered() || !sim.failures().empty(); }, ticks * period + 60'000'000);
    require(sim.failures().empty(), label + ": " + sim.failures());
    require(done, label + ": not every stream was delivered completely");
    require(sim.violation.empty(), label + ": " + sim.violation);
    outcome.seconds = static_cast<double>(sim.world.now - first) / 1e6;
    for (const auto& n : sim.nodes)
        for (unsigned k = 0; k < topology.endpoints; ++k) {
            if (k == n->index) continue;
            const PeerStatus status = n->endpoint->peer(k); // traffic of one direction of one link, start to last delivery
            outcome.bytes_per_s = std::max(outcome.bytes_per_s, static_cast<double>(status.bytes_sent) / outcome.seconds);
            outcome.datagrams_per_s = std::max(outcome.datagrams_per_s, static_cast<double>(status.datagrams_sent) / outcome.seconds);
        }
    // The hashes of every exchanged frame are compared between every pair, and all are equal.
    const std::uint64_t last_hash = (static_cast<std::uint64_t>(ticks) - 1) / 30 * 30;
    const auto verified = [&] {
        for (const auto& n : sim.nodes)
            for (unsigned k = 0; k < topology.endpoints; ++k)
                if (k != n->index && !(n->endpoint->peer(k).hash_verified && n->endpoint->peer(k).hash_verified_frame == last_hash)) return false;
        return true;
    };
    require(sim.run(verified, 20'000'000), label + ": not every hash was compared; " + sim.failures());
    require(sim.failures().empty(), label + ": " + sim.failures());
    // Nothing is outstanding once every acknowledgement and the report of the last hash have come back.
    const auto flushed = [&] {
        for (const auto& n : sim.nodes) if (!n->endpoint->flushed()) return false;
        return true;
    };
    require(sim.run(flushed, 5'000'000) && sim.failures().empty(), label + ": inputs or hashes are still outstanding at the end");
    for (const auto& n : sim.nodes) {
        require(n->endpoint->state() == State::running && n->endpoint->error_endpoint() == -1, label + ": a machine is not running at the end");
        outcome.max_lag = std::max(outcome.max_lag, n->max_lag);
        outcome.late_lag = std::max(outcome.late_lag, n->late_lag);
        outcome.rejected += n->endpoint->counters().malformed + n->endpoint->counters().foreign;
        outcome.lost += n->link.lost;
        unsigned remote_ports = 0;
        for (unsigned port = 0; port < port_count; ++port) remote_ports += n->endpoint->remote_port(port) ? 1 : 0;
        std::uint64_t accepted = 0;
        for (unsigned k = 0; k < topology.endpoints; ++k) {
            if (k == n->index) continue;
            const PeerStatus status = n->endpoint->peer(k);
            accepted += status.input_frames_new;
            outcome.repair_blocks += status.repair_blocks_sent;
            outcome.repair_frames += status.repair_frames_sent;
            outcome.duplicates += status.input_frames_duplicate;
            outcome.frames_sent += status.input_frames_sent;
            require(status.input_frames_out_of_window == 0, label + ": frames fell outside the receive window");
            require(status.linked && status.started && status.rtt_min_us != 0, label + ": peer status at the end");
            // Everything was received: nobody is ahead of anybody.
            require(status.local_advantage == 0 && status.remote_advantage >= -1 && status.remote_advantage <= profile.lag_bound,
                    label + ": frame advantage at the end is " + std::to_string(status.local_advantage) + " / " + std::to_string(status.remote_advantage));
        }
        // Exactly once: every frame of every remote port was accepted as new exactly one time.
        require(accepted == static_cast<std::uint64_t>(ticks) * remote_ports, label + ": frames accepted as new differ from frames delivered");
        outcome.frames_new += accepted;
    }
    require(outcome.max_lag <= profile.lag_bound, label + ": lag " + std::to_string(outcome.max_lag) + " frames exceeds " + std::to_string(profile.lag_bound));
    require(outcome.late_lag <= profile.late_lag_bound,
            label + ": lag after recovery " + std::to_string(outcome.late_lag) + " frames exceeds " + std::to_string(profile.late_lag_bound));
    if (profile.impairment.corrupt > 0) require(outcome.rejected > 0, label + ": corrupted datagrams were not counted");
    if (routes != nullptr) {
        require(sim.hub.cut_drops == 0, label + ": " + std::to_string(sim.hub.cut_drops) + " datagrams were sent on a path that does not exist");
        for (const auto& n : sim.nodes) {
            const RelayCounters c = n->relay->counters();
            require(c.stray_direct == 0 && c.queue_dropped == 0 && c.blocked == 0, label + ": machine " + std::to_string(n->index) + " dropped datagrams in its relay link");
            if (profile.impairment.corrupt == 0) require(c.refused == 0, label + ": machine " + std::to_string(n->index) + " refused " + std::to_string(c.refused) + " envelopes");
            require((c.wrapped != 0) == (routes->via[n->index] != 0) && (c.unwrapped != 0) == (routes->via[n->index] != 0),
                    label + ": machine " + std::to_string(n->index) + " used envelopes where its routes say otherwise");
            require((c.forwarded != 0) == (n->index == 0 && routes->any()), label + ": machine " + std::to_string(n->index) + " forwarded, or the host did not");
            outcome.wrapped += c.wrapped;
            outcome.unwrapped += c.unwrapped;
            outcome.forwarded += c.forwarded;
            outcome.relay_refused += c.refused;
            for (unsigned port = 0; port < port_count; ++port) {
                const int owner = topology.owner[port];
                if (owner < 0 || static_cast<unsigned>(owner) == n->index) continue;
                auto& worst = routes->relayed(n->index, static_cast<unsigned>(owner)) ? outcome.relayed_lag : outcome.direct_lag;
                worst = std::max(worst, n->port_lag[port]);
            }
        }
        // Nothing is made up on the way: the host passes on at most what the members sent (the impaired links may lose and
        // repeat datagrams), and a member takes at most what the host passed on.
        if (profile.impairment.duplicate == 0) require(outcome.forwarded <= outcome.wrapped && outcome.unwrapped <= outcome.forwarded, label + ": more envelopes arrived than were sent");
    }
    return outcome;
}

void sessions() {
    Profile clean{"clean 5 ms", {}, 0, 0, 1, 1};
    clean.impairment.delay_us = 5'000;
    Profile wan{"40+-15 ms, 2% loss", {}, 0, 0, 6, 6};
    wan.impairment = {0.02, 0.01, 0.0, 40'000, 15'000};
    Profile harsh{"60+-40 ms, 30% loss, 5% dup, 2% bit flips", {}, 0, 0, 24, 24};
    harsh.impairment = {0.30, 0.05, 0.02, 60'000, 40'000};
    Profile outage{"30+-10 ms, 5% loss, 1.5 s blackout", {}, 300, 45, 54, 6}; // 45 ticks of blackout plus at most 9 to catch up
    outage.impairment = {0.05, 0.01, 0.0, 30'000, 10'000};
    const Topology* topologies[] = {&two, &three, &four, &couch, &mixed};
    const Profile* profiles[] = {&clean, &wan, &harsh, &outage};
    std::printf("%-32s %-42s %5s %5s %7s %8s %8s %7s %8s %9s\n", "topology", "network", "lag", "late", "skew ms", "repairs", "rep.frm", "dup %", "bytes/s", "dgrams/s");
    for (const Topology* topology : topologies) {
        for (const Profile* profile : profiles) {
            const Outcome o = scenario(*topology, *profile, 900, 11);
            std::printf("%-32s %-42s %5lld %5lld %7.1f %8llu %8llu %7.1f %8.0f %9.1f\n", topology->name, profile->name, static_cast<long long>(o.max_lag),
                        static_cast<long long>(o.late_lag), o.start_skew_us / 1000.0, static_cast<unsigned long long>(o.repair_blocks),
                        static_cast<unsigned long long>(o.repair_frames), 100.0 * o.duplicates / std::max<std::uint64_t>(1, o.frames_new), o.bytes_per_s, o.datagrams_per_s);
            if (profile == &clean) require(o.repair_blocks == 0 && o.rejected == 0, std::string(topology->name) + ": a clean network needed repairs or rejected datagrams");
            if (profile == &outage) require(o.repair_blocks > 0, std::string(topology->name) + ": the blackout was survived without the repair path");
        }
    }
    // More seeds on the two extremes, a long run, and other redundancy settings.
    for (std::uint64_t seed = 20; seed < 28; ++seed) {
        scenario(two, harsh, 600, seed);
        scenario(four, outage, 600, seed);
    }
    scenario(four, wan, 5400, 3); // three minutes
    for (const unsigned redundancy : {1u, 2u, 32u}) {
        const std::string label = "redundancy " + std::to_string(redundancy);
        Sim sim(mixed, outage.impairment, 40 + redundancy, 600, [&](Config& config, unsigned) { config.redundancy = redundancy; });
        require(sim.run([&] { return sim.all_started(); }, 60'000'000), label + ": no start");
        const std::uint64_t from = sim.world.now + 5'000'000;
        for (auto& n : sim.nodes) {
            n->link.impairment().outage_from = from;
            n->link.impairment().outage_until = from + 1'500'000;
        }
        require(sim.run([&] { return sim.delivered() || !sim.failures().empty(); }, 120'000'000) && sim.failures().empty() && sim.violation.empty(),
                label + ": " + sim.failures() + sim.violation);
    }
}

// ---- identity, version, configuration ---------------------------------------------------------------------------------
void expect_identity_failure(const Topology& topology, const std::function<void(Config&, unsigned)>& tweak, const char* what, unsigned odd) {
    Impairment impairment;
    impairment.delay_us = 5'000;
    Sim sim(topology, impairment, 3, 100, tweak);
    const std::string label = std::string("mismatch (") + what + ")";
    require(sim.run([&] { return sim.all_failed(); }, 5'000'000), label + ": not every machine refused");
    for (const auto& n : sim.nodes) {
        const std::string text = n->endpoint->error();
        require(n->endpoint->error_code() == Error::identity && contains(text, what), label + ": machine " + std::to_string(n->index) + " reports '" + text + "'");
        // The machines that agree with each other name the odd one; the odd one names somebody else.
        if (n->index != odd) require(contains(text, "endpoint " + std::to_string(odd) + ":"), label + ": machine " + std::to_string(n->index) + " does not name the odd one: " + text);
        else require(!contains(text, "endpoint " + std::to_string(odd) + ":"), label + ": the odd machine names itself");
        require(!n->endpoint->start_known() && n->tick == 0, label + ": a refused session started");
        // The failure names an endpoint, and the digest that endpoint sent can be read back (the caller says what differs).
        const int blamed = n->endpoint->error_endpoint();
        require(blamed >= 0 && static_cast<unsigned>(blamed) != n->index && contains(text, "endpoint " + std::to_string(blamed) + ":"),
                label + ": machine " + std::to_string(n->index) + " blames endpoint " + std::to_string(blamed));
        std::array<std::uint8_t, identity_size> theirs{};
        require(n->endpoint->peer_identity(static_cast<unsigned>(blamed), theirs) && theirs == sim.nodes[static_cast<unsigned>(blamed)]->config.identity,
                label + ": the identity of the blamed endpoint cannot be read back");
        require(!n->endpoint->peer_identity(n->index, theirs) && !n->endpoint->peer_identity(7, theirs), label + ": an identity for no peer");
    }
}
// Two games started with the same endpoint index, each listing its own address first: every datagram comes from the address
// of "endpoint 1" but says it is from endpoint 0, to endpoint 1. Nothing links and nothing is accepted; each side counts
// the datagrams against that peer and keeps the header, so that the session can tell the player what is wrong.
void same_index() {
    struct Pipe final : Link {
        std::deque<std::vector<std::uint8_t>>* out = nullptr;
        std::deque<std::vector<std::uint8_t>>* in = nullptr;
        bool send(unsigned, const std::uint8_t* data, std::size_t size) noexcept override { out->emplace_back(data, data + size); return true; }
        int receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept override {
            if (in->empty() || in->front().size() > capacity) return 0;
            std::memcpy(buffer, in->front().data(), in->front().size());
            const int size = static_cast<int>(in->front().size());
            in->pop_front();
            peer = 1; // the other game's address is this game's "endpoint 1"
            return size;
        }
    };
    std::deque<std::vector<std::uint8_t>> a_to_b, b_to_a;
    Pipe link_a, link_b;
    link_a.out = &a_to_b; link_a.in = &b_to_a;
    link_b.out = &b_to_a; link_b.in = &a_to_b;
    World world;
    TestClock clock(world, 0);
    Config config;
    config.endpoints = 2;
    config.self = 0;
    config.nonce = 11;
    Endpoint a(config, link_a, clock);
    config.nonce = 13;
    Endpoint b(config, link_b, clock);
    a.set_ready(true);
    b.set_ready(true);
    for (int step = 0; step < 400; ++step) {
        world.now += 10'000;
        a.poll();
        b.poll();
    }
    for (const Endpoint* e : {&a, &b}) {
        const auto peer = e->peer(1);
        require(e->state() != State::failed && !e->start_known() && !peer.linked, "same index: the two games linked or failed: " + std::string(e->error()));
        require(peer.misaddressed >= 20 && peer.misaddressed_from == 0 && peer.misaddressed_to == 1 && peer.datagrams_received == 0,
                "same index: " + std::to_string(peer.misaddressed) + " misaddressed datagrams, header " + std::to_string(peer.misaddressed_from) + "->" +
                    std::to_string(peer.misaddressed_to) + ", " + std::to_string(peer.datagrams_received) + " accepted");
        require(e->counters().foreign == peer.misaddressed, "same index: the rejected datagrams are not all counted as foreign");
    }
    // A healthy pair never counts one.
    Sim sim(two, Impairment{}, 9, 100);
    require(sim.run([&] { return sim.nodes[0]->tick >= 50 && sim.nodes[1]->tick >= 50; }, 10'000'000), "same index: the healthy pair did not run");
    for (const auto& n : sim.nodes) require(n->endpoint->peer(1 - n->index).misaddressed == 0, "same index: a healthy pair counted a misaddressed datagram");
}
void identity() {
    expect_identity_failure(two, [](Config& config, unsigned i) { if (i == 1) config.identity[31] ^= 1; }, "identity digest", 1);
    expect_identity_failure(three, [](Config& config, unsigned i) { if (i == 2) config.identity[0] ^= 0x80; }, "identity digest", 2);
    expect_identity_failure(four, [](Config& config, unsigned i) { if (i == 0) config.identity[7] = static_cast<std::uint8_t>(config.identity[7] + 1); }, "identity digest", 0);
    expect_identity_failure(three, [](Config& config, unsigned i) { if (i == 1) config.port_owner = {0, 1, 2, 1}; }, "port map", 1);
    expect_identity_failure(two, [](Config& config, unsigned i) { if (i == 1) config.hash_interval = 60; }, "hash interval", 1);
    expect_identity_failure(two, [](Config& config, unsigned i) { if (i == 1) { config.endpoints = 3; config.port_owner = {0, 1, 2, no_owner}; } }, "endpoint count", 1);
    { // A machine that fails in its very first poll (the other one's hellos were waiting for it) still tells the other.
        Impairment impairment;
        impairment.delay_us = 5'000;
        Sim sim(two, impairment, 5, 100, [](Config& config, unsigned i) { if (i == 1) config.identity[3] ^= 4; });
        const std::uint64_t begin = sim.world.now;
        sim.nodes[1]->awake_at = begin + 300'000;
        require(sim.run([&] { return sim.all_failed(); }, 5'000'000), "late mismatch: not every machine refused: " + sim.failures());
        for (const auto& n : sim.nodes)
            require(n->endpoint->error_code() == Error::identity && contains(n->endpoint->error(), "identity digest") &&
                        contains(n->endpoint->error(), "endpoint " + std::to_string(1 - n->index)),
                    std::string("late mismatch: '") + n->endpoint->error() + "'");
        const std::uint64_t took = sim.world.now - begin;
        require(took > 300'000 && took < 400'000, "late mismatch: took " + std::to_string(took) + " us");
        require(sim.nodes[1]->endpoint->peer(0).datagrams_sent == 2, "late mismatch: the late machine sent something besides the two hellos");
    }
    { // Three machines; the odd one is started last and fails in its very first poll, on the first hello it reads. The
      // machine whose hello it did not read yet is waiting for it all the same: it is told too, and compares for itself.
        Impairment impairment;
        impairment.delay_us = 5'000;
        Sim sim(three, impairment, 6, 100, [](Config& config, unsigned i) { if (i == 1) config.identity[9] ^= 2; });
        sim.nodes[1]->awake_at = sim.world.now + 1'000'000;
        require(sim.run([&] { return sim.all_failed(); }, 5'000'000), "late odd machine: not every machine refused: " + sim.failures());
        for (const auto& n : sim.nodes)
            require(n->endpoint->error_code() == Error::identity && contains(n->endpoint->error(), "identity digest") &&
                        (n->index == 1) != contains(n->endpoint->error(), "with endpoint 1:"),
                    "late odd machine: machine " + std::to_string(n->index) + " reports '" + n->endpoint->error() + "'");
    }
    { // The same, and nothing the odd machine sends reaches machine 2. Machine 0 refuses (it saw the difference) and says so;
      // machine 2, which can never see the difference itself, stops on that word instead of waiting for ever.
        Impairment impairment;
        impairment.delay_us = 5'000;
        Sim sim(three, impairment, 7, 100, [](Config& config, unsigned i) { if (i == 1) config.identity[9] ^= 2; });
        sim.hub.cut[1][2] = true;
        sim.nodes[1]->awake_at = sim.world.now + 1'000'000;
        require(sim.run([&] { return sim.all_failed(); }, 5'000'000), "refusal by word: not every machine stopped: " + sim.failures());
        const Endpoint& told = *sim.nodes[2]->endpoint;
        require(sim.nodes[0]->endpoint->error_code() == Error::identity && contains(sim.nodes[0]->endpoint->error(), "identity mismatch with endpoint 1:"),
                std::string("refusal by word: machine 0 reports '") + sim.nodes[0]->endpoint->error() + "'");
        require(told.error_code() == Error::left && told.error_endpoint() == 0 &&
                    contains(told.error(), "endpoint 0 refused the session before the start (it reported an identity mismatch with another endpoint)"),
                std::string("refusal by word: machine 2 reports '") + told.error() + "'");
        require(!told.start_known() && sim.nodes[2]->tick == 0, "refusal by word: a refused session started");
    }
    { // A machine that is started after the others have refused each other. They have stopped, but they still answer: it
      // gets their hellos, sees the difference with the odd one for itself and names it.
        Impairment impairment;
        impairment.delay_us = 5'000;
        Sim sim(three, impairment, 8, 100, [](Config& config, unsigned i) { if (i == 1) config.identity[9] ^= 2; });
        sim.nodes[2]->awake_at = sim.world.now + 3'000'000;
        require(sim.run([&] { return sim.nodes[0]->endpoint->state() == State::failed && sim.nodes[1]->endpoint->state() == State::failed; }, 2'000'000),
                "late starter: the two that differ did not refuse each other");
        sim.run_for(3'000'000 - (sim.world.now - 1'000'000) % 3'000'000); // until machine 2 is started
        require(sim.run([&] { return sim.all_failed(); }, 1'000'000), "late starter: a machine started after a refusal waits for ever");
        const Endpoint& late = *sim.nodes[2]->endpoint;
        require(late.error_code() == Error::identity && contains(late.error(), "identity mismatch with endpoint 1:"),
                std::string("late starter: it reports '") + late.error() + "'");
        // Stopped machines answer a few times and then fall silent, also towards each other (an answer is a hello too).
        sim.run_for(1'000'000);
        const std::uint64_t answers = sim.nodes[0]->endpoint->peer(2).datagrams_sent;
        sim.run_for(3'000'000);
        require(sim.nodes[0]->endpoint->peer(2).datagrams_sent == answers && answers <= 12, "late starter: a stopped machine keeps sending (" + std::to_string(answers) + " datagrams)");
    }
    { // A machine that is started after the other one has left (it closed before any start): it is told that the session is
      // over, and stops.
        Impairment impairment;
        impairment.delay_us = 5'000;
        Sim sim(two, impairment, 9, 100);
        sim.nodes[1]->awake_at = sim.world.now + 2'000'000;
        sim.run_for(500'000);
        sim.nodes[0]->endpoint->close();
        require(sim.run([&] { return sim.nodes[1]->endpoint->state() == State::failed; }, 3'000'000), "late starter: a machine started after the other left waits for ever");
        const Endpoint& late = *sim.nodes[1]->endpoint;
        require(late.error_code() == Error::left && late.error_endpoint() == 0 &&
                    contains(late.error(), "endpoint 0 refused the session before the start (it reported that its session is over)"),
                std::string("late starter: it reports '") + late.error() + "'");
        require(sim.world.now - 1'000'000 < 2'600'000, "late starter: told only after " + std::to_string((sim.world.now - 1'000'000) / 1000) + " ms");
    }

    { // Another protocol version, before the start.
        Impairment impairment;
        Sim sim(two, impairment, 4, 100);
        sim.nodes[0]->ready_at = sim.nodes[1]->ready_at = UINT64_MAX;
        sim.run_for(300'000);
        wire::Message hello;
        hello.header.type = wire::Type::hello;
        hello.header.from = 1; hello.header.to = 0;
        hello.header.from_epoch = sim.nodes[1]->config.nonce;
        hello.hello.endpoints = 2;
        hello.hello.hash_interval = 30;
        hello.hello.seen_mask = 2;
        auto bytes = encoded(hello);
        bytes[4] = static_cast<std::uint8_t>(protocol_version + 1);
        reseal(bytes);
        const std::uint64_t sent_before = sim.nodes[0]->endpoint->peer(1).datagrams_sent;
        sim.hub.deliver(1, 0, bytes.data(), bytes.size());
        sim.step();
        require(sim.nodes[0]->endpoint->error_code() == Error::version &&
                contains(sim.nodes[0]->endpoint->error(), "endpoint 1 speaks protocol version " + std::to_string(protocol_version + 1)),
                std::string("version mismatch: ") + sim.nodes[0]->endpoint->error());
        require(sim.nodes[0]->endpoint->peer(1).datagrams_sent >= sent_before + 2, "version mismatch: the peer was not told");
    }
    { // Invalid configurations fail at construction, without an exception, and stay silent.
        World world;
        Hub hub;
        TestClock clock(world, 0);
        HubLink link(hub, 0);
        const auto refused = [&](const std::function<void(Config&)>& change, const char* what) {
            Config config;
            config.nonce = 1;
            change(config);
            Endpoint endpoint(config, link, clock);
            endpoint.poll();
            require(endpoint.state() == State::failed && endpoint.error_code() == Error::config && contains(endpoint.error(), "invalid configuration"),
                    std::string("accepted configuration: ") + what);
            require(!endpoint.send_local(0, 0, {}) && hub.pending(1) == 0, std::string("a refused configuration sent something: ") + what);
        };
        refused([](Config& c) { c.endpoints = 1; }, "one endpoint");
        refused([](Config& c) { c.endpoints = 5; }, "five endpoints");
        refused([](Config& c) { c.self = 2; }, "self outside the endpoints");
        refused([](Config& c) { c.nonce = 0; }, "nonce 0");
        refused([](Config& c) { c.redundancy = 0; }, "redundancy 0");
        refused([](Config& c) { c.redundancy = 33; }, "redundancy 33");
        refused([](Config& c) { c.hash_interval = 0; }, "hash interval 0");
        refused([](Config& c) { c.hash_interval = 256; }, "hash interval 256");
        refused([](Config& c) { c.port_owner = {0, 0, no_owner, no_owner}; }, "an endpoint without a port");
        refused([](Config& c) { c.port_owner = {0, 1, 2, no_owner}; }, "a port owned by an endpoint that does not exist");
        refused([](Config& c) { c.port_owner = {0, 1, -2, no_owner}; }, "a negative owner");
    }
}

// ---- desync ----------------------------------------------------------------------------------------------------------
void desync() {
    Profile wan;
    wan.impairment = {0.05, 0.02, 0.0, 40'000, 20'000};
    for (const unsigned liar : {0u, 2u}) {
        Sim sim(three, wan.impairment, 50 + liar, 900);
        sim.nodes[liar]->bad_hash_from = 300; // from frame 300 on this machine's state differs
        require(sim.run([&] { return sim.all_failed(); }, 60'000'000), "desync: not every machine stopped: " + sim.failures());
        unsigned compared = 0;
        for (const auto& n : sim.nodes) {
            const std::string text = n->endpoint->error();
            require(n->endpoint->error_code() == Error::desync && contains(text, "desync at frame 300"), "desync: machine " + std::to_string(n->index) + " reports '" + text + "'");
            if (contains(text, "local ")) {
                ++compared;
                char local[17], remote[17];
                const bool lying = n->index == liar;
                std::snprintf(local, sizeof local, "%016llx", static_cast<unsigned long long>(hash_of(300) ^ (lying ? 1 : 0)));
                std::snprintf(remote, sizeof remote, "%016llx", static_cast<unsigned long long>(hash_of(300) ^ (lying ? 0 : 1)));
                require(contains(text, std::string("local ") + local + " remote " + remote), "desync: wrong hash values in '" + text + "'");
                if (!lying) require(contains(text, "(endpoint " + std::to_string(liar) + ")"), "desync: the differing machine is not named in '" + text + "'");
            } else {
                require(contains(text, "reported by endpoint"), "desync: '" + text + "'");
            }
            require(n->tick > 300, "desync: reported before frame 300 existed");
            // Everything before the bad frame was compared equal with the peers that were heard.
            for (unsigned k = 0; k < 3; ++k)
                if (k != n->index && (k == liar || n->index == liar) && n->endpoint->peer(k).hash_verified)
                    require(n->endpoint->peer(k).hash_verified_frame <= 270, "desync: a frame at or past 300 counts as verified with the differing machine");
        }
        require(compared >= 1, "desync: no machine compared the hashes itself");
    }
}

// A machine that keeps playing but stops reporting state hashes must not switch the check off silently.
void hash_starvation() {
    Impairment impairment;
    impairment.delay_us = 10'000;
    Sim sim(three, impairment, 61, 100000);
    sim.nodes[2]->no_hash_from = 90; // frames 0, 30 and 60 are still reported
    require(sim.run([&] { return sim.all_failed(); }, 120'000'000), "hash starvation: not every machine stopped: " + sim.failures());
    unsigned noticed = 0;
    for (unsigned index = 0; index < 2; ++index) {
        const Node& n = *sim.nodes[index];
        const std::string text = n.endpoint->error();
        // Whoever commits the frame first notices; the other one may hear of it before it gets there itself.
        if (n.endpoint->error_code() == Error::timeout && contains(text, "endpoint 2 sent no state hash for frame 90")) ++noticed;
        else require(n.endpoint->error_code() == Error::left && contains(text, "stopped with an error"), "hash starvation: machine " + std::to_string(index) + " reports '" + text + "'");
        // 64 hashes are remembered: the hash of frame 90 is given up when frame 90 + 64 * 30 is committed.
        require(n.tick >= 2010 && n.tick <= 2014, "hash starvation: noticed at tick " + std::to_string(n.tick));
        require(n.endpoint->peer(2).hash_verified && n.endpoint->peer(2).hash_verified_frame == 60, "hash starvation: wrong last verified frame");
        require(n.endpoint->peer(1 - index).hash_verified_frame >= 1950, "hash starvation: the honest pair stopped comparing");
    }
    require(noticed >= 1, "hash starvation: nobody named the missing hash");
    require(sim.nodes[2]->endpoint->error_code() == Error::left && contains(sim.nodes[2]->endpoint->error(), "stopped with an error"),
            std::string("hash starvation: the mute machine reports '") + sim.nodes[2]->endpoint->error() + "'");

    // A machine that leaves out single hashes (frontiers it could not hash) but keeps sending later ones is not missing:
    // nobody stops, and every frame that both sides hashed is compared.
    Sim gaps(three, impairment, 62, 2400);
    gaps.nodes[2]->hash_skip = true; // frames 30, 90, 150, ... are never sent by machine 2
    require(gaps.run([&] { return gaps.delivered() || !gaps.failures().empty(); }, 200'000'000) && gaps.failures().empty(),
            "hash gaps: " + gaps.failures());
    gaps.run_for(2'000'000);
    require(gaps.failures().empty(), "hash gaps: " + gaps.failures());
    for (unsigned index = 0; index < 2; ++index) {
        const PeerStatus with_gaps = gaps.nodes[index]->endpoint->peer(2), full = gaps.nodes[index]->endpoint->peer(1 - index);
        require(with_gaps.hash_verified && with_gaps.hash_verified_frame == 2340 && with_gaps.hashes_compared == 40,
                "hash gaps: compared " + std::to_string(with_gaps.hashes_compared) + " hashes with the machine that skips, through frame " +
                std::to_string(with_gaps.hash_verified_frame));
        require(full.hash_verified_frame == 2370 && full.hashes_compared == 80, "hash gaps: the two full machines compared " + std::to_string(full.hashes_compared));
    }
}

// ---- silence, goodbye, back-pressure, restart ----------------------------------------------------------------------------
void silence() {
    Impairment impairment;
    impairment.delay_us = 5'000;
    Sim sim(three, impairment, 6, 100000);
    require(sim.run([&] { return sim.nodes[0]->tick >= 100; }, 20'000'000), "silence: no start");
    sim.nodes[2]->link.impairment().blackhole = true; // nothing machine 2 sends arrives any more
    const std::uint64_t cut = sim.world.now;
    sim.run_for(1'500'000);
    for (unsigned i = 0; i < 2; ++i) {
        const Endpoint& ep = *sim.nodes[i]->endpoint;
        require(ep.state() == State::running && ep.peer(2).silent && !ep.peer(1 - i).silent, "silence: status after 1.5 s on machine " + std::to_string(i));
        require(!ep.flushed(), "silence: a machine with unacknowledged inputs reports nothing outstanding");
    }
    require(sim.run([&] { return sim.nodes[0]->endpoint->state() == State::failed && sim.nodes[1]->endpoint->state() == State::failed; }, 20'000'000),
            "silence: the silent peer was never given up");
    const std::uint64_t waited = sim.world.now - cut;
    require(waited >= 10'000'000 && waited <= 10'300'000, "silence: gave up after " + std::to_string(waited / 1000) + " ms, not about 10 s");
    for (unsigned i = 0; i < 2; ++i) {
        const Endpoint& ep = *sim.nodes[i]->endpoint;
        require(ep.error_code() == Error::timeout && contains(ep.error(), "endpoint 2 timed out") && ep.error_endpoint() == 2, std::string("silence: ") + ep.error());
    }
    sim.run_for(100'000);
    // The cut-off machine still hears the others, and is told that they stopped.
    require(sim.nodes[2]->endpoint->error_code() == Error::left && contains(sim.nodes[2]->endpoint->error(), "stopped with an error"),
            std::string("silence: the silent machine reports '") + sim.nodes[2]->endpoint->error() + "'");

    // A complete cut between two machines: both give up on their own.
    Sim pair(two, impairment, 7, 100000);
    require(pair.run([&] { return pair.nodes[0]->tick >= 50; }, 20'000'000), "silence: no start (pair)");
    for (auto& n : pair.nodes) n->link.impairment().blackhole = true;
    require(pair.run([&] { return pair.all_failed(); }, 20'000'000), "silence: a dead link was never given up");
    for (const auto& n : pair.nodes) require(n->endpoint->error_code() == Error::timeout, std::string("silence (pair): ") + n->endpoint->error());

    // Before the start nobody is given up, unless a connect timeout is configured.
    Sim waiting(two, impairment, 8, 100);
    waiting.nodes[1]->link.impairment().blackhole = true;
    waiting.run_for(30'000'000);
    require(waiting.failures().empty() && waiting.nodes[0]->endpoint->state() == State::connecting, "silence: a machine gave up before the start");
    Sim limited(two, impairment, 9, 100, [](Config& config, unsigned) { config.connect_timeout_us = 3'000'000; });
    limited.nodes[1]->link.impairment().blackhole = true;
    limited.run_for(3'200'000);
    require(limited.nodes[0]->endpoint->error_code() == Error::timeout && contains(limited.nodes[0]->endpoint->error(), "no start: endpoint 1 has not answered for 3000 ms"),
            std::string("silence: connect timeout reports '") + limited.nodes[0]->endpoint->error() + "'");
    // The connect timeout is about a peer that does not answer, not about one that takes its time: a machine that is linked but
    // not ready for ten seconds (it is still getting to the point where it can connect) is waited for; when it then falls silent,
    // the wait ends three seconds later.
    Sim slow(two, impairment, 10, 100, [](Config& config, unsigned) { config.connect_timeout_us = 3'000'000; });
    slow.nodes[1]->ready_at = UINT64_MAX;
    slow.run_for(10'000'000);
    require(slow.failures().empty() && slow.nodes[0]->endpoint->state() != State::failed && !slow.nodes[0]->endpoint->start_known(),
            "silence: a peer that answers but is not ready yet was given up: " + slow.failures());
    slow.nodes[1]->link.impairment().blackhole = true;
    slow.run_for(2'500'000);
    require(slow.nodes[0]->endpoint->state() != State::failed, "silence: a peer that fell silent before the start was given up too early");
    slow.run_for(1'000'000);
    require(slow.nodes[0]->endpoint->error_code() == Error::timeout && contains(slow.nodes[0]->endpoint->error(), "no start: endpoint 1 has not answered for 3000 ms"),
            std::string("silence: a peer that fell silent before the start reports '") + slow.nodes[0]->endpoint->error() + "'");
}

void goodbye() {
    Impairment impairment;
    impairment.delay_us = 20'000;
    Sim sim(three, impairment, 12, 100000);
    require(sim.run([&] { return sim.nodes[1]->tick >= 100; }, 20'000'000), "goodbye: no start");
    sim.nodes[1]->endpoint->close();
    sim.nodes[1]->endpoint->close(); // idempotent
    require(sim.nodes[1]->endpoint->state() == State::closed, "goodbye: close() did not close");
    const std::uint64_t at = sim.world.now;
    require(sim.run([&] { return sim.nodes[0]->endpoint->state() == State::failed && sim.nodes[2]->endpoint->state() == State::failed; }, 1'000'000),
            "goodbye: the others did not notice");
    require(sim.world.now - at <= 30'000, "goodbye: noticed only after " + std::to_string((sim.world.now - at) / 1000) + " ms");
    for (const unsigned i : {0u, 2u}) {
        const Endpoint& ep = *sim.nodes[i]->endpoint;
        require(ep.error_code() == Error::left && contains(ep.error(), "endpoint 1 left the session"), std::string("goodbye: ") + ep.error());
    }
    require(!sim.nodes[1]->endpoint->send_local(1, sim.nodes[1]->tick, {}), "goodbye: a closed endpoint accepted an input");
}

// The last acknowledgement of a stream is lost. The sender repeats its last frames; the receiver holds them all already and
// has nothing of its own left to send. It must acknowledge again, or the repeats never end.
void last_ack() {
    Impairment impairment;
    impairment.delay_us = 5'000;
    Sim sim(two, impairment, 81, 200);
    require(sim.run([&] { return sim.nodes[0]->tick == 200 && sim.nodes[1]->tick == 200; }, 20'000'000), "last ack: no session");
    sim.nodes[1]->link.impairment().blackhole = true; // machine 1 still receives; what it acknowledges from now on is lost
    sim.run_for(200'000);
    const std::uint64_t unanswered = sim.nodes[0]->endpoint->peer(1).input_frames_sent;
    sim.run_for(100'000);
    require(sim.nodes[0]->endpoint->peer(1).input_frames_sent > unanswered, "last ack: the scenario did not lose the last acknowledgement");
    sim.nodes[1]->link.impairment().blackhole = false;
    sim.run_for(2'000'000);
    require(sim.failures().empty() && sim.delivered(), "last ack: " + sim.failures());
    const std::uint64_t settled = sim.nodes[0]->endpoint->peer(1).input_frames_sent;
    sim.run_for(2'000'000);
    const std::uint64_t later = sim.nodes[0]->endpoint->peer(1).input_frames_sent;
    require(later == settled, "last ack: " + std::to_string(later - settled) + " frames were repeated in 2 s to a peer that holds them all");
}

// A finite session: every endpoint knows how many frames there are. Whoever is done first says goodbye; for the others
// that is no failure once they hold all its frames, and they go on with each other until they are done themselves.
void finish() {
    Impairment impairment;
    impairment.delay_us = 20'000;
    impairment.jitter_us = 10'000;
    impairment.loss = 0.05;
    const unsigned frames = 300;
    const auto finite = [&](Config& config, unsigned) { config.total_frames = frames; };
    Sim sim(three, impairment, 71, frames, finite);
    const std::uint32_t last_hash = (frames - 1) / 30 * 30;
    const auto settled = [&] {
        for (const auto& n : sim.nodes) {
            if (n->endpoint->state() != State::running || !n->endpoint->flushed()) return false;
            for (unsigned k = 0; k < 3; ++k)
                if (k != n->index && !n->endpoint->peer(k).gone && n->endpoint->peer(k).hash_verified_frame != last_hash) return false;
        }
        return true;
    };
    require(sim.run([&] { return (sim.delivered() && settled()) || !sim.failures().empty(); }, 60'000'000) && sim.failures().empty(),
            "finish: the session did not complete; " + sim.failures());
    sim.nodes[2]->endpoint->close(); // machine 2 is done first
    sim.run_for(500'000);
    for (unsigned i = 0; i < 2; ++i) {
        const Endpoint& ep = *sim.nodes[i]->endpoint;
        require(ep.state() == State::running && ep.error_code() == Error::none && ep.error_endpoint() == -1,
                std::string("finish: a machine took the goodbye of a finished peer for a failure: ") + ep.error());
        require(ep.peer(2).gone && !ep.peer(1 - i).gone && ep.flushed(), "finish: the finished peer is not marked gone on machine " + std::to_string(i));
    }
    // The two that remain are still a session: nothing is sent to the one that left, and its silence is not a timeout.
    const std::uint64_t sent_to_gone = sim.nodes[0]->endpoint->peer(2).datagrams_sent;
    sim.run_for(12'000'000);
    for (unsigned i = 0; i < 2; ++i)
        require(sim.nodes[i]->endpoint->state() == State::running, std::string("finish: 12 s after a peer finished: ") + sim.nodes[i]->endpoint->error());
    require(sim.nodes[0]->endpoint->peer(2).datagrams_sent == sent_to_gone, "finish: datagrams are still sent to a peer that has gone");
    require(!sim.nodes[0]->endpoint->peer(1).silent, "finish: the two remaining machines stopped talking");
    sim.nodes[1]->endpoint->close();
    sim.run_for(500'000);
    const Endpoint& last = *sim.nodes[0]->endpoint;
    require(last.state() == State::running && last.peer(1).gone && last.peer(2).gone && last.flushed(), std::string("finish: the last machine: ") + last.error());

    // A goodbye while frames are still missing ends the session for everybody, finite or not.
    Sim early(three, impairment, 72, frames, finite);
    require(early.run([&] { return early.nodes[1]->tick >= 100; }, 20'000'000), "finish: no start");
    early.nodes[1]->endpoint->close();
    require(early.run([&] { return early.nodes[0]->endpoint->state() == State::failed && early.nodes[2]->endpoint->state() == State::failed; }, 2'000'000),
            "finish: an early goodbye went unnoticed");
    for (const unsigned i : {0u, 2u}) {
        const Endpoint& ep = *early.nodes[i]->endpoint;
        require(ep.error_code() == Error::left && contains(ep.error(), "endpoint 1 left the session") && !ep.peer(1).gone,
                std::string("finish: early goodbye: ") + ep.error());
    }
}

void backpressure() {
    Impairment impairment;
    impairment.delay_us = 5'000;
    Sim sim(two, impairment, 13, 100000);
    sim.nodes[1]->draining = false; // machine 1's session never takes what arrives
    require(sim.run([&] { return sim.nodes[0]->endpoint->state() == State::failed; }, 120'000'000), "back-pressure: the sender never stopped");
    const Endpoint& sender = *sim.nodes[0]->endpoint;
    require(sender.error_code() == Error::backpressure && contains(sender.error(), "endpoint 1 has not acknowledged port 0 beyond frame 256"),
            std::string("back-pressure: ") + sender.error());
    // The receiver holds exactly its window, the sender exactly its history; nothing grew beyond.
    require(sim.nodes[0]->tick == receive_window + send_history && sim.nodes[0]->send_refused, "back-pressure: refused at frame " + std::to_string(sim.nodes[0]->tick));
    require(sim.nodes[0]->endpoint->peer(1).input_frames_new == sim.nodes[0]->expect[1], "back-pressure: the sender's own receive side stopped working");
    sim.run_for(200'000);
    const Endpoint& receiver = *sim.nodes[1]->endpoint;
    require(receiver.peer(0).input_frames_new == receive_window && receiver.peer(0).input_frames_out_of_window > 0, "back-pressure: the receiver's window");
    require(receiver.error_code() == Error::left, std::string("back-pressure: the receiver reports '") + receiver.error() + "'");
    // What it held is still delivered, in order.
    std::uint64_t frame = 0, count = 0;
    PadInput input;
    while (sim.nodes[1]->endpoint->next(0, frame, input)) {
        require(frame == count && input == input_of(0, frame), "back-pressure: the held frames are not in order");
        ++count;
    }
    require(count == receive_window, "back-pressure: " + std::to_string(count) + " frames were held");
}

void restart() {
    for (const bool polite : {true, false}) {
        Impairment impairment;
        impairment.delay_us = 10'000;
        impairment.loss = 0.1;
        Sim sim(two, impairment, 14 + polite, 300);
        sim.nodes[1]->ready_at = UINT64_MAX; // machine 1 is not ready: nothing starts
        sim.run_for(1'000'000);
        require(sim.nodes[0]->endpoint->peer(1).linked && !sim.all_started() && sim.nodes[0]->endpoint->state() == State::ready, "restart: first handshake");
        // The program on machine 1 is started again (with or without saying goodbye first).
        Node& node = *sim.nodes[1];
        if (polite) node.endpoint->close();
        node.config.nonce += 2;
        node.endpoint = std::make_unique<Endpoint>(node.config, node.link, node.clock);
        node.ready_at = sim.world.now + 300'000;
        node.ready_set = false;
        require(sim.run([&] { return sim.delivered() || !sim.failures().empty(); }, 60'000'000) && sim.failures().empty() && sim.violation.empty(),
                "restart: " + sim.failures() + sim.violation);
    }
    // After the start a restarted program cannot come back: its hellos are ignored and the old run times out.
    Impairment impairment;
    impairment.delay_us = 10'000;
    Sim sim(two, impairment, 16, 100000);
    require(sim.run([&] { return sim.nodes[0]->tick >= 60; }, 20'000'000), "restart: no start");
    Node& node = *sim.nodes[1];
    node.config.nonce += 2;
    node.endpoint = std::make_unique<Endpoint>(node.config, node.link, node.clock);
    node.ticking = false;
    require(sim.run([&] { return sim.nodes[0]->endpoint->state() == State::failed; }, 20'000'000), "restart: the old session never ended");
    require(sim.nodes[0]->endpoint->error_code() == Error::timeout && sim.nodes[0]->endpoint->counters().foreign > 50 && !node.endpoint->start_known(),
            std::string("restart after the start: ") + sim.nodes[0]->endpoint->error());
}

// ---- hostile and stray datagrams -----------------------------------------------------------------------------------------
void strays() {
    Impairment impairment;
    impairment.delay_us = 5'000;
    Sim sim(three, impairment, 17, 600);
    require(sim.run([&] { return sim.nodes[0]->tick >= 100; }, 20'000'000), "strays: no start");
    Rng rng(99);
    const Config& victim = sim.nodes[0]->config;
    const Config& sender = sim.nodes[1]->config;
    std::uint64_t injected = 0;
    const auto inject = [&](unsigned from, std::vector<std::uint8_t> bytes) {
        sim.hub.deliver(from, 0, bytes.data(), bytes.size());
        ++injected;
    };
    const auto header = [&](wire::Message& m, wire::Type type) {
        m.header.type = type;
        m.header.from = 1; m.header.to = 0;
        m.header.from_epoch = sender.nonce;
        m.header.to_epoch = victim.nonce;
    };
    for (int round = 0; round < 3000; ++round) {
        std::vector<std::uint8_t> noise(1 + rng.below(200));
        for (auto& byte : noise) byte = static_cast<std::uint8_t>(rng.next());
        inject(1 + rng.below(2), noise); // noise
        wire::Message m;
        switch (round % 8) {
            case 0: // a report for an earlier run of the victim
                header(m, wire::Type::report);
                m.header.to_epoch ^= 0x10;
                break;
            case 1: // a report from an unknown run of the sender
                header(m, wire::Type::report);
                m.header.from_epoch ^= 0x10;
                break;
            case 2: // an input block for a port the sender does not own
                header(m, wire::Type::input);
                m.input.block_count = 1;
                m.input.blocks[0].port = 2;
                m.input.blocks[0].count = 4;
                m.input.blocks[0].first = static_cast<std::uint32_t>(sim.nodes[0]->expect[2]);
                break;
            case 3: // an acknowledgement of frames that were never sent
                header(m, wire::Type::input);
                m.input.ack_count = 1;
                m.input.acks[0] = {0, 1'000'000};
                break;
            case 4: // an acknowledgement for a port that is not the victim's
                header(m, wire::Type::input);
                m.input.ack_count = 1;
                m.input.acks[0] = {2, 0};
                break;
            case 5: // a hash for a frame that is never hashed
                header(m, wire::Type::hash);
                m.hash.count = 1;
                m.hash.entries[0] = {31, rng.next()};
                break;
            case 6: // a goodbye addressed to somebody else
                header(m, wire::Type::bye);
                m.header.to = 2;
                break;
            case 7: // a correct datagram of machine 1, arriving as if machine 2 had sent it
                header(m, wire::Type::bye);
                break;
        }
        inject(round % 8 == 7 ? 2 : 1, encoded(m));
        if (round % 10 == 0) sim.step();
    }
    require(sim.run([&] { return sim.delivered() || !sim.failures().empty(); }, 60'000'000) && sim.failures().empty() && sim.violation.empty(),
            "strays: " + sim.failures() + sim.violation);
    const Counters counters = sim.nodes[0]->endpoint->counters();
    require(counters.malformed + counters.foreign == injected, "strays: " + std::to_string(counters.malformed + counters.foreign) + " of " +
                                                                    std::to_string(injected) + " stray datagrams were counted");
    require(counters.malformed >= 4 * 375 && counters.foreign >= 4 * 375, "strays: the split between malformed and foreign is implausible");
}

// ---- API contract --------------------------------------------------------------------------------------------------------
void contract() {
    Impairment impairment;
    impairment.delay_us = 5'000;
    { // send_local before the start is refused without consequences; out of order after it is a usage error
        Sim sim(two, impairment, 18, 0);
        Endpoint& ep = *sim.nodes[0]->endpoint;
        require(!ep.send_local(0, 0, {}) && ep.state() != State::failed, "contract: send_local before the start");
        require(ep.local_port(0) && !ep.local_port(1) && ep.remote_port(1) && !ep.remote_port(0) && !ep.remote_port(2) && !ep.local_port(7), "contract: port ownership");
        std::uint64_t frame;
        PadInput input;
        require(!ep.next(1, frame, input) && !ep.next(0, frame, input) && !ep.next(9, frame, input), "contract: next() without data");
        require(sim.run([&] { return sim.all_started(); }, 10'000'000), "contract: no start");
        require(ep.state() == State::starting && ep.send_local(0, 0, {1, 2, 3}), "contract: send_local once the start is known");
        require(!ep.send_local(0, 2, {}) && ep.error_code() == Error::usage && contains(ep.error(), "got frame 2, expected 1"), std::string("contract: ") + ep.error());
    }
    { // a foreign port
        Sim sim(two, impairment, 19, 0);
        require(sim.run([&] { return sim.all_started(); }, 10'000'000), "contract: no start");
        Endpoint& ep = *sim.nodes[0]->endpoint;
        require(!ep.send_local(1, 0, {}) && ep.error_code() == Error::usage && contains(ep.error(), "not a local port"), "contract: send_local for a remote port");
    }
    { // hashes: only multiples of the interval, ascending
        Sim sim(two, impairment, 20, 0);
        require(sim.run([&] { return sim.all_started(); }, 10'000'000), "contract: no start");
        Endpoint& ep = *sim.nodes[0]->endpoint;
        require(ep.wants_hash(0) && !ep.wants_hash(1) && ep.wants_hash(30), "contract: wants_hash");
        require(ep.submit_hash(7, 1) && ep.wants_hash(0), "contract: a frame that is not exchanged must be ignored");
        require(ep.submit_hash(30, 2) && !ep.wants_hash(0) && !ep.wants_hash(30) && ep.wants_hash(60), "contract: ascending hashes");
        require(!ep.submit_hash(0, 3) && !ep.submit_hash(30, 3) && ep.state() != State::failed, "contract: a hash out of order must be refused quietly");
    }
    { // the start instant is the same for a machine that becomes ready late, and never in the past
        Sim sim(four, impairment, 21, 30);
        sim.nodes[3]->ready_at = sim.world.now + 4'000'000;
        sim.run_for(3'900'000);
        require(!sim.nodes[0]->endpoint->start_known() && sim.nodes[0]->endpoint->state() == State::ready && sim.nodes[3]->endpoint->state() == State::connecting,
                "contract: started although one machine was not ready");
        require(sim.run([&] { return sim.delivered(); }, 20'000'000), "contract: no delivery after a late ready");
    }
}

// The frame advantage tells which machine runs ahead: the signal the session needs to keep the machines in step.
void advantage() {
    Impairment impairment;
    impairment.delay_us = 20'000;
    Sim sim(two, impairment, 22, 100000);
    sim.nodes[1]->tick_us = period * 99 / 100; // machine 1 runs one percent fast
    require(sim.run([&] { return sim.nodes[0]->tick >= 600; }, 60'000'000) && sim.failures().empty() && sim.violation.empty(), "advantage: " + sim.failures());
    const PeerStatus slow = sim.nodes[0]->endpoint->peer(1), fast = sim.nodes[1]->endpoint->peer(0);
    require(sim.nodes[1]->tick >= sim.nodes[0]->tick + 5, "advantage: machine 1 did not get ahead");
    // The machine ahead sees its own lead from both sides: its view is larger than what the peer reports, and vice versa.
    require(fast.local_advantage - fast.remote_advantage >= 8, "advantage: the fast machine sees " + std::to_string(fast.local_advantage) + " / " + std::to_string(fast.remote_advantage));
    require(slow.local_advantage - slow.remote_advantage <= -8, "advantage: the slow machine sees " + std::to_string(slow.local_advantage) + " / " + std::to_string(slow.remote_advantage));
    require(slow.rtt_min_us >= 40'000 && slow.rtt_min_us <= 43'000 && slow.rtt_us >= 40'000 && slow.rtt_us <= 60'000,
            "advantage: round trip measured as " + std::to_string(slow.rtt_min_us) + " / " + std::to_string(slow.rtt_us) + " us on a 2 x 20 ms path");
    // The same in time: machine 1 is about 6 periods (200 ms) ahead by now.
    const auto ahead_us = [](const PeerStatus& s) { return (static_cast<double>(s.local_advantage_us) - static_cast<double>(s.remote_advantage_us)) / 2.0; };
    require(fast.advantage_known && slow.advantage_known && ahead_us(fast) > 4.5 * period && ahead_us(fast) < 7.5 * period &&
            ahead_us(slow) < -4.5 * period && ahead_us(slow) > -7.5 * period,
            "advantage: in time the fast machine is " + std::to_string(ahead_us(fast)) + " us ahead, the slow one " + std::to_string(ahead_us(slow)));

    // Less than a frame, which a count of frames cannot see: machine 1 starts every tick 10 ms (0.3 period) after machine 0, on
    // a path of 20 ms each way. Machine 0 sees the other's frame 30 ms after its own, machine 1 only 10 ms: half the difference
    // is the offset, to the millisecond of the poll. Jitter and loss do not move it (the smallest of the last frames counts).
    for (const bool rough : {false, true}) {
        Impairment path;
        path.delay_us = 20'000;
        if (rough) { path.jitter_us = 6'000; path.loss = 0.03; }
        Sim offset(two, path, rough ? 24 : 23, 100000);
        offset.nodes[1]->phase_us = 10'000;
        require(offset.run([&] { return offset.nodes[0]->tick >= 300; }, 30'000'000) && offset.failures().empty() && offset.violation.empty(),
                "advantage in time: " + offset.failures());
        const PeerStatus first = offset.nodes[0]->endpoint->peer(1), second = offset.nodes[1]->endpoint->peer(0);
        const std::string seen = std::to_string(first.local_advantage_us) + " / " + std::to_string(first.remote_advantage_us) + " us on machine 0, " +
                                 std::to_string(second.local_advantage_us) + " / " + std::to_string(second.remote_advantage_us) + " us on machine 1";
        require(first.advantage_known && second.advantage_known, "advantage in time: not known after 300 ticks");
        const double slack = rough ? 3'500 : 1'500;
        require(std::abs(ahead_us(first) - 10'000) <= slack && std::abs(ahead_us(second) + 10'000) <= slack,
                std::string("advantage in time") + (rough ? " (jitter, loss)" : "") + ": an offset of 10000 us is seen as " + seen);
        std::printf("advantage in time%s: tick clocks 10 ms apart on a 2 x 20 ms path: machine 0 sees %.1f ms ahead (%d / %d us), machine 1 %.1f ms (%d / %d us)\n",
                    rough ? " (6 ms jitter, 3% loss)" : "", ahead_us(first) / 1000.0, first.local_advantage_us, first.remote_advantage_us,
                    ahead_us(second) / 1000.0, second.local_advantage_us, second.remote_advantage_us);
        // A machine that stands still is seen as late at once, before its next frame comes: machine 1 stops for half a second.
        if (!rough) {
            offset.nodes[1]->ticking = false;
            require(offset.run([&, until = offset.world.now + 500'000] { return offset.world.now >= until; }, 2'000'000), "advantage in time: the pause did not pass");
            const PeerStatus waiting = offset.nodes[0]->endpoint->peer(1);
            require(waiting.local_advantage_us > 400'000, "advantage in time: a peer that stood still for 500 ms is seen " +
                    std::to_string(waiting.local_advantage_us) + " us late");
        }
    }
}
// ---- relay through the host (sk2_net_relay.hpp) ---------------------------------------------------------------------------
Routes routes_of(const char* text, unsigned endpoints) {
    Routes routes;
    require(parse_routes(text, endpoints, routes), std::string("routes '") + text + "' were refused");
    return routes;
}

void relay_routes() {
    Routes r;
    require(parse_routes("", 3, r) && !r.any() && to_text(r, 3) == "-" && parse_routes("-", 4, r) && !r.any(), "no routes");
    require(parse_routes("1-2", 3, r) && r.relayed(1, 2) && r.relayed(2, 1) && !r.relayed(0, 1) && !r.relayed(1, 0) && to_text(r, 3) == "1-2", "one pair");
    require(parse_routes("3-1,2-1,2-3", 4, r) && to_text(r, 4) == "1-2,1-3,2-3" && valid_routes(r, 4) && !valid_routes(r, 3), "a pure star, in any order");
    for (const char* bad : {"0-1", "1-0", "1-1", "1-3", "1-2,", ",1-2", "1-2,1-2", "1-2,2-1", "12", "1_2", "a-b", "1-2 ", " 1-2", "1-2;2-3", "1-", "-1"})
        require(!parse_routes(bad, 3, r), std::string("routes '") + bad + "' were taken for 3 endpoints");
    require(!parse_routes("1-4", 4, r) && !parse_routes("1-2", 2, r), "routes beyond the session");
    Routes one_sided;
    one_sided.via[1] = 1u << 2;
    Routes with_host;
    with_host.via[0] = 1u << 1;
    with_host.via[1] = 1u << 0;
    require(!valid_routes(one_sided, 3) && !valid_routes(with_host, 3) && valid_routes(Routes{}, 2) && !valid_routes(Routes{}, 5), "what a route table may say");
    std::uint8_t mask = 0xFF;
    require(parse_endpoints("", mask) && mask == 0 && parse_endpoints("2", mask) && mask == 0b0100 && parse_endpoints("1,3", mask) && mask == 0b1010 &&
                parse_endpoints("3,0,1", mask) && mask == 0b1011,
            "lists of endpoints");
    for (const char* bad : {"4", "1,", ",1", "1,1", "12", "1 2", "a", "1;2", "-"})
        require(!parse_endpoints(bad, mask), std::string("the endpoint list '") + bad + "' was taken");
}

// The rules of the envelope, with the relay links alone on a perfect hub: what goes where, and everything the host and a
// member refuse.
void relay_rules() {
    const Routes routes = routes_of("1-2", 4); // 1 <-> 2 through the host; everybody else directly
    const std::uint32_t session = 0x51A7E5EDu;
    Hub hub;
    HubLink h0(hub, 0), h1(hub, 1), h2(hub, 2), h3(hub, 3);
    RelayLink host(h0, 4, 0, routes, session), one(h1, 4, 1, routes, session), two(h2, 4, 2, routes, session), three(h3, 4, 3, routes, session);
    HubLink* raw[4] = {&h0, &h1, &h2, &h3};
    const std::vector<std::uint8_t> datagram = {'S', 'K', '2', 'N', 9, 8, 7, 6, 5};
    std::uint8_t buffer[max_wire + 8];
    unsigned peer = 99;
    const auto empty = [&] { return hub.pending(0) == 0 && hub.pending(1) == 0 && hub.pending(2) == 0 && hub.pending(3) == 0; };

    // 1 -> 2: to the host in an envelope, from there to 2 unchanged; 2's endpoint gets the datagram as coming from 1.
    require(one.send(2, datagram.data(), datagram.size()) && hub.pending(0) == 1 && hub.pending(2) == 0, "a relayed datagram did not go to the host alone");
    host.pump();
    require(hub.pending(0) == 0 && hub.pending(2) == 1 && host.counters().forwarded == 1 && host.counters().forwarded_bytes == datagram.size() + relay_overhead,
            "the host did not pass the envelope on");
    require(two.receive(peer, buffer, sizeof buffer) == static_cast<int>(datagram.size()) && peer == 1 && std::equal(datagram.begin(), datagram.end(), buffer),
            "the addressee did not get the datagram as it was sent, from its sender");
    require(host.receive(peer, buffer, sizeof buffer) == 0 && one.counters().wrapped == 1 && two.counters().unwrapped == 1 && empty(), "counters, or something was left over");
    // Pairs that are direct, the host included, are plain datagrams as without any relay.
    require(one.send(3, datagram.data(), datagram.size()) && hub.pending(3) == 1 && three.receive(peer, buffer, sizeof buffer) == static_cast<int>(datagram.size()) && peer == 1,
            "a direct pair");
    require(one.send(0, datagram.data(), datagram.size()) && host.receive(peer, buffer, sizeof buffer) == static_cast<int>(datagram.size()) && peer == 1 &&
                host.send(2, datagram.data(), datagram.size()) && two.receive(peer, buffer, sizeof buffer) == static_cast<int>(datagram.size()) && peer == 0,
            "the host's own datagrams");
    require(!one.send(1, datagram.data(), datagram.size()) && !one.send(4, datagram.data(), datagram.size()) && !one.send(2, datagram.data(), 0) &&
                !one.send(2, buffer, max_datagram + 1) && empty(),
            "a send that cannot be was accepted");

    const auto envelope = [&](unsigned from, unsigned to, std::uint32_t id, const std::vector<std::uint8_t>& content, unsigned version = relay_version, unsigned zero = 0) {
        std::vector<std::uint8_t> bytes = {'S', 'K', '2', 'R', static_cast<std::uint8_t>(version), static_cast<std::uint8_t>(from), static_cast<std::uint8_t>(to),
                                           static_cast<std::uint8_t>(zero)};
        for (unsigned byte = 0; byte < 4; ++byte) bytes.push_back(static_cast<std::uint8_t>(id >> (8 * byte)));
        bytes.insert(bytes.end(), content.begin(), content.end());
        return bytes;
    };
    std::vector<std::uint8_t> large(max_datagram + 1, 0);
    std::copy_n(datagram.begin(), 4, large.begin());
    std::vector<std::uint8_t> largest(max_datagram, 0);
    std::copy_n(datagram.begin(), 4, largest.begin());
    struct Case { const char* what; unsigned source; std::vector<std::uint8_t> bytes; };
    const Case refused_by_host[] = {
        {"from a member it does not name", 3, envelope(1, 2, session, datagram)},
        {"of another session", 1, envelope(1, 2, session + 1, datagram)},
        {"for a pair that is direct", 1, envelope(1, 3, session, datagram)},
        {"for the host", 1, envelope(1, 0, session, datagram)},
        {"for its own sender", 1, envelope(1, 1, session, datagram)},
        {"that names the host as sender", 1, envelope(0, 2, session, datagram)},
        {"for an endpoint beyond the session", 1, envelope(1, 7, session, datagram)},
        {"of another version", 1, envelope(1, 2, session, datagram, relay_version + 1)},
        {"with the reserved byte set", 1, envelope(1, 2, session, datagram, relay_version, 1)},
        {"with a lobby datagram inside", 1, envelope(1, 2, session, {'S', 'K', '2', 'L', 2, 1, 0, 0, 0, 0})},
        {"with an envelope inside", 1, envelope(1, 2, session, envelope(1, 2, session, datagram))},
        {"with nothing inside", 1, envelope(1, 2, session, {})},
        {"that is shorter than its header", 1, {'S', 'K', '2', 'R', 1, 1, 2}},
        {"that is larger than a session datagram allows", 1, envelope(1, 2, session, large)},
    };
    for (const Case& c : refused_by_host) {
        const RelayCounters before = host.counters();
        raw[c.source]->send(0, c.bytes.data(), c.bytes.size());
        host.pump();
        const RelayCounters after = host.counters();
        require(after.refused == before.refused + 1 && after.forwarded == before.forwarded && empty() && host.receive(peer, buffer, sizeof buffer) == 0,
                std::string("the host did not refuse an envelope ") + c.what);
    }
    // The largest session datagram still passes, and only once.
    require(one.send(2, largest.data(), largest.size()), "the largest datagram was not sent");
    host.pump();
    require(hub.pending(2) == 1 && two.receive(peer, buffer, sizeof buffer) == static_cast<int>(max_datagram) && peer == 1 && two.receive(peer, buffer, sizeof buffer) == 0 && empty(),
            "the largest session datagram did not pass through the host");

    // A member takes an envelope only from the host, for itself, from a member that its routes say is relayed; and nothing
    // plain from such a member.
    const Case refused_by_member[] = {
        {"that did not come from the host", 3, envelope(1, 2, session, datagram)},
        {"for another member", 0, envelope(2, 1, session, datagram)},
        {"from a member that is direct", 0, envelope(3, 2, session, datagram)},
        {"of another session", 0, envelope(1, 2, session ^ 0x100u, datagram)},
    };
    for (const Case& c : refused_by_member) {
        const RelayCounters before = two.counters();
        raw[c.source]->send(2, c.bytes.data(), c.bytes.size());
        require(two.receive(peer, buffer, sizeof buffer) == 0 && two.counters().refused == before.refused + 1 && two.counters().unwrapped == before.unwrapped && empty(),
                std::string("a member did not refuse an envelope ") + c.what);
    }
    h1.send(2, datagram.data(), datagram.size());
    require(two.receive(peer, buffer, sizeof buffer) == 0 && two.counters().stray_direct == 1 && empty(), "a plain datagram from a relayed member was taken");

    // The test block: no plain datagram to or from the endpoints it names; the others are not touched.
    RelayLink blocked(h1, 4, 1, Routes{}, session, static_cast<std::uint8_t>(1u << 3));
    require(blocked.send(3, datagram.data(), datagram.size()) && empty() && blocked.counters().blocked == 1, "a datagram for a blocked endpoint was sent");
    h3.send(1, datagram.data(), datagram.size());
    h0.send(1, datagram.data(), datagram.size());
    require(blocked.receive(peer, buffer, sizeof buffer) == static_cast<int>(datagram.size()) && peer == 0 && blocked.receive(peer, buffer, sizeof buffer) == 0 &&
                blocked.counters().blocked == 2,
            "a datagram from a blocked endpoint was taken, or one from another endpoint was not");

    // With the forwarding thread, the host's endpoint finds its own datagrams in a queue. One that it does not empty is
    // bounded: the rest is dropped and counted, and nothing is delivered twice.
    host.set_threaded(true);
    for (unsigned n = 0; n < 600; ++n) {
        std::vector<std::uint8_t> numbered = datagram;
        numbered.push_back(static_cast<std::uint8_t>(n));
        numbered.push_back(static_cast<std::uint8_t>(n >> 8));
        h3.send(0, numbered.data(), numbered.size());
    }
    require(host.receive(peer, buffer, sizeof buffer) == 0, "a threaded relay link took datagrams from the inner link in receive()");
    for (unsigned n = 0; n < 4; ++n) host.pump();
    unsigned taken = 0;
    for (int size; (size = host.receive(peer, buffer, sizeof buffer)) > 0; ++taken)
        require(peer == 3 && size == static_cast<int>(datagram.size() + 2) && (buffer[datagram.size()] | (buffer[datagram.size() + 1] << 8)) == static_cast<int>(taken),
                "the queue changed the order or the content of what it held");
    const RelayCounters queued = host.counters();
    require(taken == queued.queue_high && taken >= 256 && taken + queued.queue_dropped == 600 && queued.queue_dropped > 0 && empty(), "the queue is not bounded, or lost count");
}

// Sessions in which pairs of members have no path to each other, over the same bad networks as the mesh. A relayed pair has
// two hops: twice the delay, and twice the chance to lose a datagram.
void relay_sessions() {
    Profile clean{"clean 5 ms", {}, 0, 0, 1, 1};
    clean.impairment.delay_us = 5'000;
    Profile wan{"40+-15 ms, 2% loss", {}, 0, 0, 9, 9};
    wan.impairment = {0.02, 0.01, 0.0, 40'000, 15'000};
    Profile harsh{"60+-40 ms, 30% loss, 5% dup, 2% bit flips", {}, 0, 0, 90, 90}; // half of what a relayed pair sends is lost
    harsh.impairment = {0.30, 0.05, 0.02, 60'000, 40'000};
    Profile outage{"30+-10 ms, 5% loss, 1.5 s blackout", {}, 300, 45, 70, 12};
    outage.impairment = {0.05, 0.01, 0.0, 30'000, 10'000};
    const struct { const Topology* topology; const char* routes; const char* what; } cases[] = {
        {&three, "1-2", "3 machines, 1<->2 via host"},
        {&four, "1-2,1-3,2-3", "4 machines, a pure star"},
        {&four, "1-2", "4 machines, 1<->2 via host"},
        {&four, "1-3,2-3", "4 machines, 3 reaches only the host"},
        {&mixed, "1-2", "3 machines (one x2), 1<->2 via host"},
    };
    const Profile* profiles[] = {&clean, &wan, &harsh, &outage};
    std::printf("%-38s %-42s %6s %7s %9s %9s\n", "relay", "network", "direct", "relayed", "forwarded", "refused");
    for (const auto& c : cases) {
        const Routes routes = routes_of(c.routes, c.topology->endpoints);
        for (const Profile* profile : profiles) {
            const Outcome o = scenario(*c.topology, *profile, 900, 13, &routes);
            std::printf("%-38s %-42s %6lld %7lld %9llu %9llu\n", c.what, profile->name, static_cast<long long>(o.direct_lag), static_cast<long long>(o.relayed_lag),
                        static_cast<unsigned long long>(o.forwarded), static_cast<unsigned long long>(o.relay_refused));
            require(o.relayed_lag >= 0 && o.forwarded > 0, std::string(c.what) + ": nothing was relayed");
            if (profile == &clean) require(o.relayed_lag <= 1 && o.direct_lag <= 1 && o.repair_blocks == 0, std::string(c.what) + ": a clean network gave lag or repairs");
        }
    }
    for (std::uint64_t seed = 30; seed < 36; ++seed) {
        const Routes star = routes_of("1-2,1-3,2-3", 4), pair = routes_of("1-2", 3);
        scenario(four, harsh, 600, seed, &star);
        scenario(three, outage, 600, seed, &pair);
    }
    // Control: the same cut without the route. The two members never link, and nobody starts.
    {
        Impairment impairment;
        impairment.delay_us = 5'000;
        Sim sim(three, impairment, 5, 60);
        sim.hub.cut[1][2] = sim.hub.cut[2][1] = true;
        require(!sim.run([&] { return sim.all_started(); }, 5'000'000) && !sim.nodes[1]->endpoint->peer(2).linked && sim.nodes[1]->endpoint->peer(0).linked,
                "two members without a path to each other started a session without a relay: the cut proves nothing");
    }
}

// The host's game looks at its link once per tick. With the forwarding thread a relayed datagram does not wait for that; in
// the control (no thread) it waits for the host's next tick, and the pair that depends on the host sees its inputs later.
void relay_prompt() {
    const Routes routes = routes_of("1-2", 3);
    std::int64_t lag[2] = {0, 0};
    for (int threaded = 1; threaded >= 0; --threaded) {
        Impairment impairment;
        impairment.delay_us = 5'000;
        Sim sim(three, impairment, 7, 600, {}, &routes);
        sim.nodes[0]->poll_at_ticks = true;
        if (threaded) {
            sim.pump_host = true;
            sim.nodes[0]->relay->set_threaded(true);
        }
        const std::string label = threaded ? "host polls at ticks, forwarding thread" : "host polls at ticks, no forwarding thread";
        require(sim.run([&] { return sim.all_started(); }, 60'000'000), label + ": no start: " + sim.failures());
        require(sim.run([&] { return sim.delivered() || !sim.failures().empty(); }, 600 * period + 60'000'000) && sim.failures().empty() && sim.violation.empty(),
                label + ": " + sim.failures() + sim.violation);
        lag[threaded] = std::max(sim.nodes[1]->port_lag[2], sim.nodes[2]->port_lag[1]);
        std::printf("relay: %-44s relayed pair lag %lld frames, direct %lld; host forwarded %llu\n", label.c_str(), static_cast<long long>(lag[threaded]),
                    static_cast<long long>(std::max(sim.nodes[1]->port_lag[0], sim.nodes[2]->port_lag[0])),
                    static_cast<unsigned long long>(sim.nodes[0]->relay->counters().forwarded));
    }
    require(lag[1] <= 1, "with the forwarding thread a relayed pair lags " + std::to_string(lag[1]) + " frames on a clean 5 ms network");
    require(lag[0] > lag[1], "without the forwarding thread the relayed pair did not lag more: the test does not show what the thread is for");
}

void relay_group() {
    relay_routes();
    relay_rules();
    relay_prompt();
    relay_sessions();
}

} // namespace

// Without an argument: every group. With one: only the group of that name (e.g. `sk2-net-test sessions`).
int main(int argc, char** argv) {
    const struct { const char* name; void (*run)(); } groups[] = {
        {"codec", codec},       {"contract", contract}, {"identity", identity},  {"same-index", same_index},  {"desync", desync},   {"silence", silence},
        {"goodbye", goodbye},   {"last-ack", last_ack}, {"finish", finish},     {"restart", restart},   {"back-pressure", backpressure},
        {"strays", strays},     {"advantage", advantage}, {"hash-starvation", hash_starvation}, {"sessions", sessions}, {"relay", relay_group}, {"lobby", lobby_group},
    };
    unsigned ran = 0;
    for (const auto& group : groups) {
        if (argc > 1 && std::string(argv[1]) != group.name) continue;
        ++ran;
        try {
            group.run();
        } catch (const std::exception& error) {
            std::cerr << "net test failed (" << group.name << "): " << error.what() << '\n';
            return 1;
        }
    }
    if (ran == 0) {
        std::cerr << "net test: no group named '" << argv[1] << "'\n";
        return 2;
    }
    std::cout << (argc > 1 ? "net transport test group passed\n" : "net transport tests passed\n");
    return 0;
}
