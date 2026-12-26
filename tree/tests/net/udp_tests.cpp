// SK2 network transport over real UDP sockets on 127.0.0.1: the socket wrapper alone (addresses, attribution of a
// datagram to a peer, strangers), then whole sessions of 2, 3 and 4 endpoints in this process with injected loss,
// duplication, delay, reordering and bit flips on top of the real sockets, driven by the real clock. Timing is not
// asserted here (the deterministic tests do that); completeness, order, content, hashes and the error paths are.
#include "sim.hpp"
#include "sk2_net.hpp"
#include "sk2_net_lobby.hpp"
#include "sk2_net_relay.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace sk2::net;
using namespace sk2::net::test;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

class SteadyClock final : public Clock {
public:
    std::uint64_t now_us() noexcept override {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
};
void nap() { std::this_thread::sleep_for(std::chrono::microseconds(300)); }

std::uint64_t mix(std::uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}
PadInput input_of(unsigned port, std::uint64_t frame) {
    const std::uint64_t h = mix(frame * 8 + port + 1);
    return {static_cast<std::uint16_t>(h), static_cast<std::int8_t>(h >> 16), static_cast<std::int8_t>(h >> 24)};
}
std::uint64_t hash_of(std::uint64_t frame) { return mix(frame + 0x5EED0000ull); }
std::string loopback(std::uint16_t port) { return "127.0.0.1:" + std::to_string(port); }

// ---- the socket wrapper alone ----------------------------------------------------------------------------------------------
void wrapper() {
    std::string error;
    UdpLink closed;
    std::uint8_t buffer[64] = {1, 2, 3};
    unsigned peer = 9;
    require(!closed.send(0, buffer, 3) && closed.receive(peer, buffer, sizeof buffer) < 0 && closed.local_port() == 0, "a link that is not open works");
    for (const char* bad : {"", "localhost:5000", "127.0.0.1", "127.0.0.1:", "127.0.0.1:65536", "127.0.0.1:12x", "300.0.0.1:5000", "127.0.0.1:5000 ", ":5000",
                            "::1:5000", "1.2.3.4.5:6", "127.0.0.1:-1"}) {
        UdpLink link;
        error.clear();
        require(!link.open(bad, error) && !error.empty(), std::string("bind address accepted: '") + bad + "'");
        require(!link.set_peer(1, bad, error), std::string("peer address accepted: '") + bad + "'");
    }
    UdpLink a, b, stranger;
    require(a.open("127.0.0.1:0", error) && b.open("127.0.0.1:0", error) && stranger.open("127.0.0.1:0", error), "open on a free port: " + error);
    require(a.local_port() != 0 && b.local_port() != 0 && a.local_port() != b.local_port(), "local_port after binding to port 0");
    // Indices 0..3 are the endpoints and relay_peer (4) is a relay server that is no endpoint; nothing beyond.
    require(!a.set_peer(link_peers, loopback(b.local_port()).c_str(), error) && !a.set_peer(1, "127.0.0.1:0", error), "a peer index beyond the relay's or a peer port 0 was accepted");
    {
        UdpLink with_relay, relay;
        std::uint8_t taken[16];
        unsigned from = 99;
        const auto wait_for = [](const auto& done) { // loopback delivers within microseconds; half a second is for a loaded machine
            for (int tries = 0; tries < 1700; ++tries) {
                if (done()) return true;
                nap();
            }
            return false;
        };
        require(with_relay.open("127.0.0.1:0", error) && relay.open("127.0.0.1:0", error) && with_relay.set_peer(relay_peer, loopback(relay.local_port()).c_str(), error) &&
                    relay.set_peer(0, loopback(with_relay.local_port()).c_str(), error),
                "a relay server's address at relay_peer: " + error);
        require(with_relay.send(relay_peer, buffer, 3) && wait_for([&] { return relay.receive(from, taken, sizeof taken) == 3; }) && from == 0, "a datagram to the relay server did not arrive");
        require(relay.send(0, buffer, 5) && wait_for([&] { return with_relay.receive(from, taken, sizeof taken) == 5; }) && from == relay_peer, "a datagram from the relay server was not attributed to relay_peer");
    }
    require(!a.send(1, buffer, 3), "a datagram was sent to a peer without an address");
    require(a.set_peer(1, loopback(b.local_port()).c_str(), error) && b.set_peer(0, loopback(a.local_port()).c_str(), error), "set_peer: " + error);
    { // a second socket cannot take the same port
        UdpLink clash;
        require(!clash.open(loopback(a.local_port()).c_str(), error) && contains(error, "bind"), "a bound port was bound again");
    }
    require(a.receive(peer, buffer, sizeof buffer) == 0, "an idle socket reported a datagram");
    {
        // The largest datagram a socket carries is a session datagram in the relay's envelope; one byte more is refused.
        const std::vector<std::uint8_t> large(max_wire + 1, 0x33);
        require(!a.send(1, buffer, 0) && !a.send(1, large.data(), max_wire + 1), "an empty or oversized datagram was sent");
    }
    // Both directions, attributed to the right endpoint index.
    std::vector<std::uint8_t> payload(max_datagram);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::uint8_t>(mix(i));
    require(a.send(1, payload.data(), payload.size()) && b.send(0, payload.data(), 7), "send on loopback");
    std::vector<std::uint8_t> incoming(2000);
    int size = 0;
    for (int tries = 0; tries < 2000 && (size = b.receive(peer, incoming.data(), incoming.size())) == 0; ++tries) nap();
    require(size == static_cast<int>(max_datagram) && peer == 0 && std::equal(payload.begin(), payload.end(), incoming.begin()), "the largest datagram did not arrive intact");
    for (int tries = 0; tries < 2000 && (size = a.receive(peer, incoming.data(), incoming.size())) == 0; ++tries) nap();
    require(size == 7 && peer == 1, "the reply did not arrive, or was attributed to the wrong endpoint");
    // A stranger (an address that is no configured peer) is dropped and counted, also between datagrams of a peer.
    require(stranger.set_peer(0, loopback(a.local_port()).c_str(), error), "set_peer: " + error);
    for (int i = 0; i < 20; ++i) require(stranger.send(0, payload.data(), 100), "the stranger could not send");
    require(b.send(0, payload.data(), 9), "send on loopback");
    // Loopback does not promise an order between two sending sockets: wait for both the peer's datagram and the count.
    int got = 0;
    unsigned got_from = 9;
    for (int tries = 0; tries < 2000 && (got == 0 || a.foreign() != 20); ++tries) {
        size = a.receive(peer, incoming.data(), incoming.size());
        if (size > 0) { got = size; got_from = peer; }
        else nap();
    }
    require(got == 9 && got_from == 1 && a.foreign() == 20, "strangers: size " + std::to_string(got) + ", counted " + std::to_string(a.foreign()));
    require(a.last_stranger() == loopback(stranger.local_port()) && b.last_stranger().empty(), "the stranger's address is '" + a.last_stranger() + "'");
    // A bind that fails says why in plain words and keeps the numeric code: an address that is not this machine's (192.0.2.1
    // is reserved for documentation), and a port that is taken.
    {
        UdpLink elsewhere, taken;
        std::string why;
        require(!elsewhere.open("192.0.2.1:47999", why) && why.find("cannot use address 192.0.2.1:47999: it is not an address of this PC (bind failed, socket error ") == 0,
                "a foreign bind address reports '" + why + "'");
        require(!taken.open(loopback(a.local_port()).c_str(), why) &&
                why.find("port " + std::to_string(a.local_port()) + " is already in use on this PC") == 0 && why.find("socket error ") != std::string::npos,
                "a taken port reports '" + why + "'");
    }
    // A peer whose program is not running: its port is closed. Windows hands the answer to every datagram sent there (ICMP
    // "port unreachable") to the NEXT recvfrom of the socket as an error (WSAECONNRESET). That must not be a link error and
    // must not hide a datagram that waits behind it; it is counted. Other systems do not report it on an unconnected socket.
    {
        UdpLink gone;
        require(gone.open("127.0.0.1:0", error), "open on a free port: " + error);
        const std::uint16_t closed_port = gone.local_port();
        gone.close();
        require(a.set_peer(2, loopback(closed_port).c_str(), error), "set_peer: " + error);
        const std::uint64_t before = a.unreachable();
        for (int i = 0; i < 5; ++i) {
            require(a.send(2, payload.data(), 32), "a datagram to a closed port could not be sent");
            nap();
        }
        require(b.send(0, payload.data(), 11), "send on loopback");
        bool failed = false;
        got = 0;
        got_from = 9;
        for (int tries = 0; tries < 2000 && got == 0; ++tries) {
            size = a.receive(peer, incoming.data(), incoming.size());
            failed = failed || size < 0;
            if (size > 0) { got = size; got_from = peer; }
            else nap();
        }
        for (int tries = 0; tries < 200; ++tries) { // whatever is still reported for the closed port is skipped as well
            failed = failed || a.receive(peer, incoming.data(), incoming.size()) != 0;
            nap();
        }
        require(!failed, "a datagram sent to a closed port made receive() fail or return something");
        require(got == 11 && got_from == 1, "a datagram sent to a closed port hid the next one: size " + std::to_string(got));
#ifdef _WIN32
        require(a.unreachable() > before, "the closed port was not reported (WSAECONNRESET) or not counted");
#endif
        std::cout << "udp wrapper: " << a.unreachable() - before << " port-unreachable reports skipped after 5 datagrams to a closed port\n";
    }
    // Closing frees the port; the link can be opened again.
    const std::uint16_t port = a.local_port();
    a.close();
    a.close();
    require(a.local_port() == 0 && !a.send(1, buffer, 3), "a closed link still works");
    UdpLink again;
    require(again.open(loopback(port).c_str(), error), "the port of a closed link is still taken: " + error);
}

// ---- sessions over loopback with injected impairment ---------------------------------------------------------------------
struct Machine {
    Machine(Clock& clock, const Impairment& impairment, std::uint64_t seed) : link(udp, clock, impairment, seed) {}
    UdpLink udp;
    ImpairedLink link;
    Config config;
    std::unique_ptr<Endpoint> endpoint;
    std::uint64_t tick = 0, hash_next = 0;
    std::array<std::uint64_t, port_count> expect{};
};
struct Session {
    SteadyClock clock;
    std::vector<std::unique_ptr<Machine>> machines;
    unsigned ticks;
    std::uint64_t period;
    std::string violation;

    Session(unsigned endpoints, const std::array<std::int8_t, port_count>& owner, const Impairment& impairment, unsigned ticks_, std::uint64_t period_)
        : ticks(ticks_), period(period_) {
        std::string error;
        for (unsigned i = 0; i < endpoints; ++i) {
            machines.push_back(std::make_unique<Machine>(clock, impairment, 100 + i));
            require(machines[i]->udp.open("127.0.0.1:0", error), "open: " + error);
        }
        for (unsigned i = 0; i < endpoints; ++i) {
            Machine& m = *machines[i];
            for (unsigned k = 0; k < endpoints; ++k)
                if (k != i) require(m.udp.set_peer(k, loopback(machines[k]->udp.local_port()).c_str(), error), "set_peer: " + error);
            m.config.endpoints = endpoints;
            m.config.self = i;
            m.config.port_owner = owner;
            m.config.identity.fill(0x5A);
            m.config.nonce = static_cast<std::uint32_t>(mix(clock.now_us() + i) | 1);
            // A session in fast motion: every timer scaled with the tick period.
            m.config.hello_interval_us = 20'000;
            m.config.start_delay_us = 200'000;
            m.config.start_resend_us = 10'000;
            m.config.resend_interval_us = period;
            m.config.ack_delay_us = period / 2;
            m.config.report_interval_us = 50'000;
            m.config.silent_us = 300'000;
            m.config.timeout_us = 1'500'000;
            m.endpoint = std::make_unique<Endpoint>(m.config, m.link, clock);
            m.endpoint->set_ready(true);
        }
    }
    void drive(Machine& m) {
        Endpoint& ep = *m.endpoint;
        ep.poll();
        const bool alive = ep.state() != State::failed && ep.state() != State::closed;
        if (alive && ep.start_known()) {
            const std::uint64_t now = clock.now_us();
            bool sent = false;
            while (m.tick < ticks && now >= ep.start_time_us() + m.tick * period) {
                for (unsigned port = 0; port < port_count; ++port)
                    if (ep.local_port(port)) require(ep.send_local(port, m.tick, input_of(port, m.tick)), std::string("send_local refused: ") + ep.error());
                ++m.tick;
                sent = true;
            }
            if (sent) ep.poll();
        }
        std::uint64_t committed = m.tick;
        for (unsigned port = 0; port < port_count; ++port) {
            if (!ep.remote_port(port)) continue;
            std::uint64_t frame = 0;
            PadInput input;
            while (ep.next(port, frame, input)) {
                if ((frame != m.expect[port] || !(input == input_of(port, frame))) && violation.empty())
                    violation = "port " + std::to_string(port) + ": frame " + std::to_string(frame) + " out of order or with wrong content";
                m.expect[port] = frame + 1;
            }
            committed = std::min(committed, m.expect[port]);
        }
        for (; m.hash_next < committed; ++m.hash_next)
            if (ep.wants_hash(m.hash_next)) ep.submit_hash(m.hash_next, hash_of(m.hash_next));
    }
    bool run(const std::function<bool()>& done, std::uint64_t max_us) {
        const std::uint64_t deadline = clock.now_us() + max_us;
        while (!done()) {
            if (clock.now_us() > deadline) return false;
            for (auto& m : machines) drive(*m);
            nap();
        }
        return true;
    }
    bool delivered() const {
        for (const auto& m : machines) {
            if (m->tick != ticks) return false;
            for (unsigned port = 0; port < port_count; ++port)
                if (m->endpoint->remote_port(port) && m->expect[port] != ticks) return false;
        }
        return true;
    }
    std::string failures() const {
        std::string text;
        for (const auto& m : machines)
            if (m->endpoint->state() == State::failed) text += std::string(m->endpoint->error()) + "; ";
        return text;
    }
};

void sessions() {
    struct Shape { const char* name; unsigned endpoints; std::array<std::int8_t, port_count> owner; };
    const Shape shapes[] = {{"2 endpoints", 2, {0, 1, no_owner, no_owner}}, {"3 endpoints", 3, {0, 1, 2, no_owner}}, {"4 endpoints", 4, {0, 1, 2, 3}},
                            {"2 endpoints x 2 players", 2, {0, 0, 1, 1}}};
    Impairment impairment;
    impairment.loss = 0.10;
    impairment.duplicate = 0.03;
    impairment.corrupt = 0.01;
    impairment.delay_us = 2'000;
    impairment.jitter_us = 6'000;
    for (const Shape& shape : shapes) {
        const unsigned ticks = 400;
        const std::uint64_t period = 3'000;
        Session session(shape.endpoints, shape.owner, impairment, ticks, period);
        const std::uint64_t begin = session.clock.now_us();
        const bool done = session.run([&] { return session.delivered() || !session.failures().empty(); }, 60'000'000);
        require(session.failures().empty(), std::string(shape.name) + ": " + session.failures());
        require(done && session.violation.empty(), std::string(shape.name) + ": streams incomplete or wrong: " + session.violation);
        const std::uint64_t last_hash = (ticks - 1) / 30 * 30;
        const auto verified = [&] {
            for (const auto& m : session.machines)
                for (unsigned k = 0; k < shape.endpoints; ++k)
                    if (k != m->config.self && !(m->endpoint->peer(k).hash_verified && m->endpoint->peer(k).hash_verified_frame == last_hash)) return false;
            return true;
        };
        require(session.run(verified, 20'000'000) && session.failures().empty(), std::string(shape.name) + ": hashes not all compared; " + session.failures());
        std::uint64_t lost = 0, repairs = 0, rejected = 0, strangers = 0;
        for (const auto& m : session.machines) {
            lost += m->link.lost;
            rejected += m->endpoint->counters().malformed + m->endpoint->counters().foreign;
            strangers += m->udp.foreign();
            for (unsigned k = 0; k < shape.endpoints; ++k)
                if (k != m->config.self) repairs += m->endpoint->peer(k).repair_blocks_sent;
        }
        require(lost > 0 && rejected > 0 && strangers == 0, std::string(shape.name) + ": the impairment did not take place");
        std::printf("udp loopback, %-24s %u frames in %.2f s: %llu datagrams dropped by the test, %llu damaged ones rejected, %llu repair blocks\n", shape.name, ticks,
                    (session.clock.now_us() - begin) / 1e6, static_cast<unsigned long long>(lost), static_cast<unsigned long long>(rejected),
                    static_cast<unsigned long long>(repairs));
    }
}

// Strangers and a goodbye during a session, without impairment.
void intruders() {
    Session session(2, {0, 1, no_owner, no_owner}, Impairment{}, 400, 4'000);
    require(session.run([&] { return session.machines[0]->tick >= 100; }, 20'000'000), "no start: " + session.failures());
    std::string error;
    UdpLink stranger;
    require(stranger.open("127.0.0.1:0", error) && stranger.set_peer(0, loopback(session.machines[0]->udp.local_port()).c_str(), error), "stranger: " + error);
    std::array<std::uint8_t, 200> junk{};
    // One datagram at a time, and the next only when the last was counted. A burst of 600 is not safe on a busy machine:
    // the kernel then delivers loopback datagrams later and in bulk, more than a socket buffer holds, and drops the rest
    // (Udp RcvbufErrors; a full send buffer shows as a refused send). That is loss in the kernel, which this test is not about.
    const auto sent = [&](UdpLink& link, std::size_t size, const char* what) {
        for (int tries = 0; !link.send(0, junk.data(), size); ++tries) {
            require(tries < 5000, what);
            for (auto& m : session.machines) session.drive(*m);
            nap();
        }
    };
    const auto counted = [&](const std::function<std::uint64_t()>& count, std::uint64_t target, const char* what) {
        for (int tries = 0; count() < target; ++tries) {
            require(tries < 5000, what);
            for (auto& m : session.machines) session.drive(*m);
            if (count() < target) nap();
        }
    };
    for (unsigned i = 0; i < 300; ++i) {
        for (std::size_t at = 0; at < junk.size(); ++at) junk[at] = static_cast<std::uint8_t>(mix(i * 1000ull + at));
        sent(stranger, 1 + i % 200, "the stranger could not send");
        counted([&] { return session.machines[0]->udp.foreign(); }, i + 1, "intruders: a stranger's datagram never arrived");
        // Junk from the peer's own address reaches the endpoint, which rejects it.
        sent(session.machines[1]->udp, 1 + i % 200, "junk from the peer's socket could not be sent");
        counted([&] { const Counters c = session.machines[0]->endpoint->counters(); return c.malformed + c.foreign; }, i + 1,
                "intruders: junk from the peer's socket never reached the endpoint");
    }
    require(session.run([&] { return session.delivered() || !session.failures().empty(); }, 60'000'000) && session.failures().empty() && session.violation.empty(),
            "intruders: " + session.failures() + session.violation);
    const Counters counters = session.machines[0]->endpoint->counters();
    require(session.machines[0]->udp.foreign() == 300, "intruders: " + std::to_string(session.machines[0]->udp.foreign()) + " of 300 stranger datagrams were dropped by the link");
    require(counters.malformed + counters.foreign == 300, "intruders: " + std::to_string(counters.malformed + counters.foreign) + " of 300 junk datagrams were rejected by the endpoint");
    // Goodbye.
    session.machines[1]->endpoint->close();
    require(session.run([&] { return session.machines[0]->endpoint->state() == State::failed; }, 5'000'000), "goodbye: not noticed");
    require(session.machines[0]->endpoint->error_code() == Error::left && contains(session.machines[0]->endpoint->error(), "endpoint 1 left the session"),
            std::string("goodbye: ") + session.machines[0]->endpoint->error());
}

// The lobby on real sockets, and the hand-over: three programs find each other through the host's address alone, agree on a
// session, and the session endpoints then take the very same sockets (the peer table comes from the lobby's START).
void lobby() {
    SteadyClock clock;
    constexpr unsigned members = 3;
    std::vector<std::unique_ptr<UdpLink>> links;
    std::vector<std::unique_ptr<Lobby>> lobbies;
    std::string error;
    for (unsigned k = 0; k < members; ++k) {
        links.push_back(std::make_unique<UdpLink>());
        require(links.back()->open("127.0.0.1:0", error), "lobby: open: " + error);
        LobbyConfig config;
        config.nonce = 500 + k;
        lobbies.push_back(std::make_unique<Lobby>(config, *links.back(), clock));
    }
    const auto wait = [&](const std::function<bool()>& done, std::uint64_t limit_us, const std::function<void()>& poll) {
        const std::uint64_t end = clock.now_us() + limit_us;
        while (clock.now_us() < end) {
            poll();
            if (done()) return true;
            nap();
        }
        return false;
    };
    const auto poll_lobbies = [&] { for (auto& lobby : lobbies) lobby->poll(); };
    Address host;
    require(parse_address_text(loopback(links[0]->local_port()), 7000, host), "lobby: the host address");
    lobbies[0]->host(2);
    for (unsigned k = 1; k < members; ++k) {
        lobbies[k]->join(host);
        require(wait([&] { return lobbies[0]->status().members == k + 1; }, 10'000'000, poll_lobbies), "lobby: joiner " + std::to_string(k) + " did not get in");
    }
    require(wait([&] { return lobbies[1]->status().members == members && lobbies[2]->status().members == members; }, 10'000'000, poll_lobbies), "lobby: no roster");
    for (unsigned k = 1; k < members; ++k) // the host saw each joiner at its real socket address
        require(to_text(lobbies[0]->status().member[k].address) == loopback(links[k]->local_port()), "lobby: the host lists a joiner at " +
                to_text(lobbies[0]->status().member[k].address));
    LobbyStart base;
    base.prologue = "battle:3";
    require(lobbies[0]->start(base), "lobby: the host could not start");
    require(wait([&] {
        for (auto& lobby : lobbies)
            if (lobby->status().phase != LobbyPhase::started) return false;
        return true;
    }, 10'000'000, poll_lobbies), "lobby: not every member started");
    // The hand-over. Every program configures its endpoint from its own copy of the START.
    std::vector<std::unique_ptr<Endpoint>> endpoints;
    for (unsigned k = 0; k < members; ++k) {
        const LobbyStart start = lobbies[k]->start_message();
        require(lobbies[k]->status().self == k && start.members == members && start.input_delay == 2 && start.prologue == "battle:3", "lobby: a member's START is wrong");
        for (unsigned j = 0; j < members; ++j)
            if (j != k) require(links[k]->set_peer(j, to_text(start.address[j]).c_str(), error), "lobby: set_peer: " + error);
        Config config;
        config.endpoints = start.members;
        config.self = k;
        config.port_owner = start.port_owner;
        config.nonce = 900 + k;
        config.identity.fill(7);
        endpoints.push_back(std::make_unique<Endpoint>(config, *links[k], clock));
        endpoints.back()->set_ready(true);
    }
    lobbies.clear(); // the lobby is over; its sockets live on
    const auto poll_endpoints = [&] { for (auto& endpoint : endpoints) endpoint->poll(); };
    require(wait([&] {
        for (auto& endpoint : endpoints)
            if (!endpoint->start_known()) return false;
        return true;
    }, 20'000'000, poll_endpoints), "lobby: the session did not start on the lobby's sockets: " + std::string(endpoints[0]->error()));
    for (unsigned k = 0; k < members; ++k)
        for (unsigned j = 0; j < members; ++j)
            if (j != k) require(endpoints[k]->state() != State::failed && endpoints[k]->peer(j).linked, "lobby: endpoint " + std::to_string(k) + " is not linked to " + std::to_string(j));
    std::printf("udp loopback, lobby of %u: roster, start, and the session on the same sockets\n", members);
}

// A peer that disappears: the socket of machine 1 is closed without a word.
void vanished() {
    Session session(2, {0, 1, no_owner, no_owner}, Impairment{}, 100000, 4'000);
    require(session.run([&] { return session.machines[0]->tick >= 100; }, 20'000'000), "no start: " + session.failures());
    session.machines[1]->udp.close();
    const std::uint64_t begin = session.clock.now_us();
    require(session.run([&] { return session.machines[0]->endpoint->state() == State::failed; }, 20'000'000), "vanished: never given up");
    const std::uint64_t waited = session.clock.now_us() - begin;
    require(session.machines[0]->endpoint->error_code() == Error::timeout && contains(session.machines[0]->endpoint->error(), "endpoint 1 timed out"),
            std::string("vanished: ") + session.machines[0]->endpoint->error());
    require(waited >= 1'400'000 && waited < 4'000'000, "vanished: gave up after " + std::to_string(waited / 1000) + " ms with a 1500 ms timeout");
}

// ---- relay through the host on real sockets (sk2_net_relay.hpp) --------------------------------------------------------------
std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// What the host's forwarding thread adds: the one-way delay of a datagram on loopback, sent directly (1 -> 3) and sent
// through the host (1 -> 0 -> 2), which sleeps on its socket between two datagrams as it does in a session. The receiver
// polls its socket without pause, so that what is measured is the way and not the receiver.
void relay_delay() {
    std::string error;
    std::array<UdpLink, 4> sockets;
    for (auto& socket : sockets) require(socket.open("127.0.0.1:0", error), "relay: open: " + error);
    for (unsigned a = 0; a < 4; ++a)
        for (unsigned b = 0; b < 4; ++b)
            if (a != b) require(sockets[a].set_peer(b, loopback(sockets[b].local_port()).c_str(), error), "relay: set_peer: " + error);
    Routes routes;
    require(parse_routes("1-2", 4, routes), "relay: routes");
    const std::uint32_t session = 0xC0FFEE01u;
    RelayLink host(sockets[0], 4, 0, routes, session), one(sockets[1], 4, 1, routes, session), two(sockets[2], 4, 2, routes, session), three(sockets[3], 4, 3, routes, session);
    RelayPump pump(host, sockets[0], 20);
    require(sockets[0].wait_readable(1) && !UdpLink().wait_readable(1), "relay: wait_readable on an open and on a closed socket");
    constexpr unsigned count = 2000;
    std::vector<std::uint64_t> direct, relayed;
    std::uint8_t datagram[32] = {'S', 'K', '2', 'N'};
    std::uint8_t buffer[max_wire];
    const auto measure = [&](RelayLink& to, unsigned addressee, unsigned number, std::vector<std::uint64_t>& into) {
        const std::uint64_t sent = now_ns();
        for (unsigned byte = 0; byte < 4; ++byte) datagram[4 + byte] = static_cast<std::uint8_t>(number >> (8 * byte));
        require(one.send(addressee, datagram, sizeof datagram), "relay: send");
        for (;;) {
            unsigned peer = 99;
            const int size = to.receive(peer, buffer, sizeof buffer);
            const std::uint64_t now = now_ns();
            if (size > 0) {
                const unsigned got = buffer[4] | (buffer[5] << 8) | (buffer[6] << 16) | (static_cast<unsigned>(buffer[7]) << 24);
                require(size == static_cast<int>(sizeof datagram) && peer == 1 && got == number, "relay: datagram " + std::to_string(number) + " arrived as " + std::to_string(got));
                into.push_back(now - sent);
                return;
            }
            require(now - sent < 2'000'000'000ull, "relay: datagram " + std::to_string(number) + " did not arrive within 2 s");
        }
    };
    for (unsigned n = 0; n < count; ++n) {
        measure(three, 3, n, direct);
        measure(two, 2, n, relayed);
        std::this_thread::sleep_for(std::chrono::microseconds(400)); // the host's thread is asleep again when the next one comes
    }
    const auto summary = [](std::vector<std::uint64_t> values, double& median, double& p99, double& worst) {
        std::sort(values.begin(), values.end());
        median = static_cast<double>(values[values.size() / 2]) / 1000.0;
        p99 = static_cast<double>(values[values.size() * 99 / 100]) / 1000.0;
        worst = static_cast<double>(values.back()) / 1000.0;
    };
    double d50, d99, dmax, r50, r99, rmax;
    summary(direct, d50, d99, dmax);
    summary(relayed, r50, r99, rmax);
    const RelayCounters counters = host.counters();
    unsigned peer = 0;
    require(counters.forwarded == count && counters.refused == 0 && counters.queue_dropped == 0 && host.receive(peer, buffer, sizeof buffer) == 0 && pump.wakeups() >= count / 2,
            "relay: the host forwarded " + std::to_string(counters.forwarded) + " of " + std::to_string(count) + " datagrams, refused " + std::to_string(counters.refused));
    std::printf("udp loopback, relay: one-way delay of %u datagrams in microseconds: direct median %.0f, 99%% %.0f, largest %.0f; through the host's forwarding thread "
                "median %.0f, 99%% %.0f, largest %.0f; the host adds %.0f in the median\n", count, d50, d99, dmax, r50, r99, rmax, r50 - d50);
    // Forwarding does not wait for anything periodic (the thread's idle wake-up is 20 ms, a game's tick 33 ms).
    require(r50 - d50 < 5'000.0, "relay: the host adds " + std::to_string(r50 - d50) + " us in the median: it does not forward when the datagram arrives");
}

// A lobby and its session on real sockets when two members have no path to each other (the test block on both stands in for
// the missing path): the lobby finds it out, the START says "1-2 through the host", and the session runs on the lobby's
// sockets with the host's forwarding thread.
void relay_session() {
    SteadyClock clock;
    constexpr unsigned members = 3;
    const std::uint8_t block[members] = {0, 1u << 2, 1u << 1};
    std::vector<std::unique_ptr<UdpLink>> links;
    std::vector<std::unique_ptr<Lobby>> lobbies;
    std::string error;
    for (unsigned k = 0; k < members; ++k) {
        links.push_back(std::make_unique<UdpLink>());
        require(links.back()->open("127.0.0.1:0", error), "relay: open: " + error);
        LobbyConfig config;
        config.nonce = 700 + k;
        config.repeat_us = 40'000; // in fast motion
        config.reach_us = 400'000;
        config.test_block = block[k];
        lobbies.push_back(std::make_unique<Lobby>(config, *links.back(), clock));
    }
    const auto wait = [&](const std::function<bool()>& done, std::uint64_t limit_us, const std::function<void()>& poll) {
        const std::uint64_t end = clock.now_us() + limit_us;
        while (clock.now_us() < end) {
            poll();
            if (done()) return true;
            nap();
        }
        return false;
    };
    const auto poll_lobbies = [&] { for (auto& lobby : lobbies) lobby->poll(); };
    Address host_address;
    require(parse_address_text(loopback(links[0]->local_port()), 7000, host_address), "relay: the host address");
    lobbies[0]->host(2);
    for (unsigned k = 1; k < members; ++k) {
        lobbies[k]->join(host_address);
        require(wait([&] { return lobbies[0]->status().members == k + 1; }, 10'000'000, poll_lobbies), "relay: joiner " + std::to_string(k) + " did not get in");
    }
    require(wait([&] {
        for (auto& lobby : lobbies)
            if (lobby->status().pair[1][2].path != LobbyPath::via_host) return false;
        return true;
    }, 10'000'000, poll_lobbies), "relay: the lobby did not find that members 1 and 2 have no path");
    require(lobbies[1]->status().probes_answered == 0 && lobbies[2]->status().probes_answered == 0, "relay: a blocked probe was answered");
    LobbyStart base;
    base.prologue = "battle:3";
    require(lobbies[0]->start(base), "relay: the host could not start");
    require(wait([&] {
        for (auto& lobby : lobbies)
            if (lobby->status().phase != LobbyPhase::started) return false;
        return true;
    }, 10'000'000, poll_lobbies), "relay: not every member started");
    // The hand-over: the same sockets, the routes of the START, the block still in place.
    struct Machine {
        std::unique_ptr<RelayLink> relay;
        std::unique_ptr<Endpoint> endpoint;
        std::uint64_t tick = 0, hash_next = 0;
        std::array<std::uint64_t, port_count> expect{};
    };
    std::vector<Machine> machines(members);
    std::unique_ptr<RelayPump> pump;
    constexpr unsigned ticks = 300;
    constexpr std::uint64_t period = 4'000;
    for (unsigned k = 0; k < members; ++k) {
        const LobbyStart start = lobbies[k]->start_message();
        require(to_text(start.routes, members) == "1-2" && start.members == members, "relay: member " + std::to_string(k) + " has the routes " + to_text(start.routes, members));
        for (unsigned j = 0; j < members; ++j)
            if (j != k) require(links[k]->set_peer(j, to_text(start.address[j]).c_str(), error), "relay: set_peer: " + error);
        machines[k].relay = std::make_unique<RelayLink>(*links[k], members, k, start.routes, start.nonce, block[k]);
        if (k == 0) pump = std::make_unique<RelayPump>(*machines[0].relay, *links[0], 20);
        Config config;
        config.endpoints = start.members;
        config.self = k;
        config.port_owner = start.port_owner;
        config.nonce = 900 + k;
        config.identity.fill(7);
        config.hello_interval_us = 20'000;
        config.start_delay_us = 200'000;
        config.start_resend_us = 10'000;
        config.resend_interval_us = period;
        config.ack_delay_us = period / 2;
        config.report_interval_us = 50'000;
        machines[k].endpoint = std::make_unique<Endpoint>(config, *machines[k].relay, clock);
        machines[k].endpoint->set_ready(true);
    }
    lobbies.clear();
    std::string violation;
    const auto drive = [&] {
        for (Machine& m : machines) {
            Endpoint& ep = *m.endpoint;
            ep.poll();
            if (ep.state() != State::failed && ep.start_known()) {
                const std::uint64_t now = clock.now_us();
                bool sent = false;
                while (m.tick < ticks && now >= ep.start_time_us() + m.tick * period) {
                    for (unsigned port = 0; port < port_count; ++port)
                        if (ep.local_port(port)) require(ep.send_local(port, m.tick, input_of(port, m.tick)), std::string("relay: send_local refused: ") + ep.error());
                    ++m.tick;
                    sent = true;
                }
                if (sent) ep.poll();
            }
            std::uint64_t committed = m.tick;
            for (unsigned port = 0; port < port_count; ++port) {
                if (!ep.remote_port(port)) continue;
                std::uint64_t frame = 0;
                PadInput input;
                while (ep.next(port, frame, input)) {
                    if ((frame != m.expect[port] || !(input == input_of(port, frame))) && violation.empty()) violation = "port " + std::to_string(port) + ", frame " + std::to_string(frame);
                    m.expect[port] = frame + 1;
                }
                committed = std::min(committed, m.expect[port]);
            }
            for (; m.hash_next < committed; ++m.hash_next)
                if (ep.wants_hash(m.hash_next)) ep.submit_hash(m.hash_next, hash_of(m.hash_next));
        }
    };
    const auto failures = [&] {
        std::string text;
        for (const Machine& m : machines)
            if (m.endpoint->state() == State::failed) text += std::string(m.endpoint->error()) + "; ";
        return text;
    };
    const std::uint64_t last_hash = (ticks - 1) / 30 * 30;
    const auto complete = [&] {
        for (unsigned k = 0; k < members; ++k) {
            const Machine& m = machines[k];
            if (m.tick != ticks) return false;
            for (unsigned port = 0; port < port_count; ++port)
                if (m.endpoint->remote_port(port) && m.expect[port] != ticks) return false;
            for (unsigned j = 0; j < members; ++j)
                if (j != k && !(m.endpoint->peer(j).hash_verified && m.endpoint->peer(j).hash_verified_frame == last_hash)) return false;
        }
        return true;
    };
    require(wait([&] { return complete() || !failures().empty(); }, 60'000'000, drive) && failures().empty() && violation.empty(),
            "relay: the session on the lobby's sockets: " + failures() + violation);
    const RelayCounters h = machines[0].relay->counters(), one = machines[1].relay->counters(), two = machines[2].relay->counters();
    require(h.forwarded > 2 * ticks / 8 && h.refused == 0 && h.queue_dropped == 0 && one.wrapped > 0 && one.unwrapped > 0 && two.wrapped > 0 && two.unwrapped > 0 &&
                one.blocked == 0 && two.blocked == 0 && one.stray_direct == 0 && two.stray_direct == 0 && one.refused == 0 && two.refused == 0,
            "relay: counters: host forwarded " + std::to_string(h.forwarded) + ", refused " + std::to_string(h.refused) + "; member 1 blocked " + std::to_string(one.blocked));
    require(machines[1].endpoint->peer(2).rtt_min_us != 0 && machines[2].endpoint->peer(1).rtt_min_us != 0, "relay: no round trip was measured over the relayed pair");
    std::printf("udp loopback, relay: lobby of 3 finds 1<->2 blocked, START says 1-2, %u frames on the same sockets: host forwarded %llu datagrams, round trip 1<->2 "
                "through the host %.2f ms (1<->0 %.2f ms)\n", ticks, static_cast<unsigned long long>(h.forwarded),
                machines[1].endpoint->peer(2).rtt_min_us / 1000.0, machines[1].endpoint->peer(0).rtt_min_us / 1000.0);
    pump.reset(); // before the sockets go
}

void relay() {
    relay_delay();
    relay_session();
}
} // namespace

int main() {
    const struct { const char* name; void (*run)(); } groups[] = {{"wrapper", wrapper}, {"sessions", sessions}, {"intruders", intruders}, {"vanished", vanished},
                                                                  {"lobby", lobby}, {"relay", relay}};
    for (const auto& group : groups) {
        try {
            group.run();
        } catch (const std::exception& error) {
            std::cerr << "net udp test failed (" << group.name << "): " << error.what() << '\n';
            return 1;
        }
    }
    std::cout << "net udp tests passed\n";
    return 0;
}
