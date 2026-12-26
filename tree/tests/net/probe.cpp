// sk2-net-probe: a stand-in for the game, to try the network transport between real machines before the session is wired
// to it. Every machine runs one instance. Each plays "a session" at 30 Hz from the agreed start: the input of a port at a
// frame and the state hash of a frame are fixed functions, so every instance can check every frame it receives and all
// hashes agree. One status line per second; exit code 0 when every remote stream arrived complete and correct.
//
//   sk2-net-probe --self 0 --bind 0.0.0.0:7777 --peer 1=100.64.0.2:7777 [--peer 2=...] [--seconds 20]
//                 [--ports 0,1,-,-] [--identity text] [--bad-hash-from FRAME]
//
// --ports names the owning endpoint of each of the four guest ports ('-' for nobody); the default gives port i to
// endpoint i. --identity stands for the session identity digest (different texts must be refused). --bad-hash-from makes
// this instance report wrong state hashes from that frame on (every instance must then stop with a desync at that frame).
#include "sk2_net.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>

namespace {
using namespace sk2::net;

class SteadyClock final : public Clock {
public:
    std::uint64_t now_us() noexcept override {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
};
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

int usage(const char* problem) {
    std::fprintf(stderr, "sk2-net-probe: %s\nusage: sk2-net-probe --self N --bind a.b.c.d:port --peer K=a.b.c.d:port [--peer ...] [--seconds S]\n"
                         "                     [--ports o,o,o,o] [--identity text] [--bad-hash-from FRAME]\n", problem);
    return 2;
}
bool number(const char* text, unsigned long long limit, unsigned long long& out) {
    if (text == nullptr || *text == '\0') return false;
    char* end = nullptr;
    out = std::strtoull(text, &end, 10);
    return *end == '\0' && out <= limit;
}
} // namespace

int main(int argc, char** argv) {
    Config config;
    config.endpoints = 0;
    std::array<std::string, max_endpoints> peer_address;
    std::string bind_address, ports, identity = "sk2-net-probe";
    unsigned long long self = 99, seconds = 20, bad_hash_from = ~0ull;
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        const char* value = i + 1 < argc ? argv[i + 1] : nullptr;
        if (value == nullptr) return usage("an option needs a value");
        ++i;
        if (option == "--self") { if (!number(value, 3, self)) return usage("--self must be 0..3"); }
        else if (option == "--bind") bind_address = value;
        else if (option == "--seconds") { if (!number(value, 86400, seconds) || seconds == 0) return usage("--seconds must be 1..86400"); }
        else if (option == "--ports") ports = value;
        else if (option == "--identity") identity = value;
        else if (option == "--bad-hash-from") { if (!number(value, 0xFFFFFFFFull, bad_hash_from)) return usage("--bad-hash-from must be a frame number"); }
        else if (option == "--peer") {
            const char* equals = std::strchr(value, '=');
            unsigned long long index = 0;
            if (equals == nullptr || !number(std::string(value, equals).c_str(), 3, index)) return usage("--peer must be K=a.b.c.d:port with K in 0..3");
            peer_address[index] = equals + 1;
        } else return usage("unknown option");
    }
    if (self > 3 || bind_address.empty()) return usage("--self and --bind are required");
    // The endpoints are 0..E-1: this one plus one --peer for every other index.
    unsigned endpoints = static_cast<unsigned>(self) + 1;
    for (unsigned k = 0; k < max_endpoints; ++k)
        if (!peer_address[k].empty()) endpoints = k + 1 > endpoints ? k + 1 : endpoints;
    for (unsigned k = 0; k < endpoints; ++k)
        if ((k == self) != peer_address[k].empty()) return usage("give one --peer for every other endpoint index below the highest, and none for --self");
    if (endpoints < 2) return usage("at least one --peer is required");
    config.endpoints = endpoints;
    config.self = static_cast<unsigned>(self);
    for (unsigned port = 0; port < port_count; ++port) config.port_owner[port] = port < endpoints ? static_cast<std::int8_t>(port) : no_owner;
    if (!ports.empty()) {
        if (ports.size() != 7 || ports[1] != ',' || ports[3] != ',' || ports[5] != ',') return usage("--ports must be four owners separated by commas, e.g. 0,0,1,-");
        for (unsigned port = 0; port < port_count; ++port) {
            const char owner = ports[port * 2];
            if (owner == '-') config.port_owner[port] = no_owner;
            else if (owner >= '0' && owner <= '3') config.port_owner[port] = static_cast<std::int8_t>(owner - '0');
            else return usage("--ports owners must be 0..3 or -");
        }
    }
    // The digest must be the same on every machine for the same text: a fixed function of the characters, not std::hash.
    std::uint64_t digest = 1469598103934665603ull;
    for (const char c : identity) digest = (digest ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    for (unsigned b = 0; b < identity_size; ++b) config.identity[b] = static_cast<std::uint8_t>(mix(digest + b));
    std::random_device random;
    SteadyClock clock;
    config.nonce = (static_cast<std::uint32_t>(random()) ^ static_cast<std::uint32_t>(clock.now_us())) | 1;

    std::string error;
    UdpLink link;
    if (!link.open(bind_address.c_str(), error)) { std::fprintf(stderr, "sk2-net-probe: %s\n", error.c_str()); return 2; }
    for (unsigned k = 0; k < endpoints; ++k)
        if (k != self && !link.set_peer(k, peer_address[k].c_str(), error)) { std::fprintf(stderr, "sk2-net-probe: endpoint %u: %s\n", k, error.c_str()); return 2; }
    Endpoint endpoint(config, link, clock);
    if (endpoint.state() == State::failed) { std::fprintf(stderr, "sk2-net-probe: %s\n", endpoint.error()); return 2; }
    endpoint.set_ready(true);
    std::printf("sk2-net-probe: endpoint %u of %u on UDP port %u, protocol %u; waiting for the others\n", config.self, endpoints, link.local_port(), protocol_version);
    std::fflush(stdout);

    const std::uint64_t period = 33'333, ticks = seconds * 30;
    std::uint64_t tick = 0, hash_next = 0, next_line = clock.now_us() + 1'000'000, finished_at = 0;
    std::array<std::uint64_t, port_count> expect{};
    std::int64_t max_lag = 0;
    bool wrong = false, complete = false, announced = false;
    for (;;) {
        endpoint.poll();
        const std::uint64_t now = clock.now_us();
        const bool alive = endpoint.state() != State::failed && endpoint.state() != State::closed;
        if (alive && endpoint.start_known()) {
            if (!announced) {
                std::printf("start agreed: frame 0 in %.0f ms\n", (static_cast<double>(endpoint.start_time_us()) - static_cast<double>(now)) / 1000.0);
                announced = true;
            }
            bool sent = false;
            while (tick < ticks && now >= endpoint.start_time_us() + tick * period) {
                for (unsigned port = 0; port < port_count; ++port)
                    if (endpoint.local_port(port)) endpoint.send_local(port, tick, input_of(port, tick));
                ++tick;
                sent = true;
            }
            if (sent) endpoint.poll();
        }
        std::uint64_t committed = tick;
        complete = tick == ticks;
        for (unsigned port = 0; port < port_count; ++port) {
            if (!endpoint.remote_port(port)) continue;
            std::uint64_t frame = 0;
            PadInput input;
            while (endpoint.next(port, frame, input)) {
                if (frame != expect[port] || !(input == input_of(port, frame))) wrong = true;
                const std::int64_t lag = static_cast<std::int64_t>(tick) - 1 - static_cast<std::int64_t>(frame);
                max_lag = lag > max_lag ? lag : max_lag;
                expect[port] = frame + 1;
            }
            committed = committed < expect[port] ? committed : expect[port];
            complete = complete && expect[port] == ticks;
        }
        for (; hash_next < committed; ++hash_next)
            if (endpoint.wants_hash(hash_next)) endpoint.submit_hash(hash_next, hash_of(hash_next) ^ (hash_next >= bad_hash_from ? 1 : 0));
        if (now >= next_line) {
            next_line += 1'000'000;
            std::printf("frames %llu/%llu, lag max %lld |", static_cast<unsigned long long>(tick), static_cast<unsigned long long>(ticks), static_cast<long long>(max_lag));
            for (unsigned k = 0; k < endpoints; ++k) {
                if (k == self) continue;
                const PeerStatus s = endpoint.peer(k);
                std::printf(" peer %u: %s rtt %.1f ms (min %.1f) adv %+d/%+d new %llu dup %llu repairs %llu sent %llu B%s |", k,
                            !s.linked ? "not linked," : s.silent ? "SILENT," : "", s.rtt_us / 1000.0, s.rtt_min_us / 1000.0, s.local_advantage, s.remote_advantage,
                            static_cast<unsigned long long>(s.input_frames_new), static_cast<unsigned long long>(s.input_frames_duplicate),
                            static_cast<unsigned long long>(s.repair_blocks_sent), static_cast<unsigned long long>(s.bytes_sent),
                            s.hash_verified ? (", hashes equal through " + std::to_string(s.hash_verified_frame)).c_str() : "");
            }
            std::printf(" rejected %llu\n", static_cast<unsigned long long>(endpoint.counters().malformed + endpoint.counters().foreign + link.foreign()));
            std::fflush(stdout);
            max_lag = 0;
        }
        if (complete && finished_at == 0) finished_at = now;
        // Stay for a moment after the last frame so that the others get what they still miss, then say goodbye.
        if (finished_at != 0 && now - finished_at > 1'500'000) break;
        if (!alive) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool failed_early = endpoint.state() == State::failed && !complete;
    if (endpoint.state() == State::failed) std::printf("%s: %s\n", complete ? "after completion" : "FAILED", endpoint.error());
    endpoint.close();
    if (wrong) std::printf("FAILED: a frame arrived out of order or with wrong content\n");
    if (!failed_early && !wrong && complete)
        std::printf("sk2-net-probe passed: %llu frames sent, every remote stream complete and correct\n", static_cast<unsigned long long>(ticks));
    return failed_early || wrong || !complete ? 1 : 0;
}
