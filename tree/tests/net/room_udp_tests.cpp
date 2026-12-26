// Rooms on a relay server (include/sk2_net_room.hpp) over real UDP sockets on 127.0.0.1: a RoomServer on a UdpLink, driven
// by a thread that sleeps on the socket exactly as the program sk2-relay-server does; three RoomLinks on sockets of their
// own enter one room; then the one-way delay of 2000 datagrams straight between two sockets and of 2000 through the server
// is measured. Loss and wrong content fail the test; timing is printed and not judged.
//
// With the path of the sk2-relay-server program as the only argument (not on Windows), the program itself is started on a
// free port, two RoomLinks meet in a room on it, and it must print its lines and end with exit code 0 on SIGINT.
#include "sk2_net.hpp"
#include "sk2_net_lobby.hpp"
#include "sk2_net_room.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace sk2::net;

[[noreturn]] void fail(const std::string& message) {
    std::printf("room udp tests FAILED: %s\n", message.c_str());
    std::fflush(stdout);
    std::exit(1);
}
void check(bool condition, const std::string& message) {
    if (!condition) fail(message);
}

class SteadyClock final : public Clock {
public:
    std::uint64_t now_us() noexcept override {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
};
std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
Address loopback(std::uint16_t port) {
    Address address;
    address.host = (127u << 24) | 1u;
    address.port = port;
    return address;
}

// A game: a socket of its own and a RoomLink on it.
struct Game {
    Game(std::uint16_t server_port, std::uint32_t nonce) {
        std::string error;
        check(socket.open("127.0.0.1:0", error), "a game's socket: " + error);
        RoomLinkConfig config;
        config.server = loopback(server_port);
        config.nonce = nonce;
        config.give_up_us = 5'000'000;
        room = std::make_unique<RoomLink>(config, socket, clock);
    }
    // Timers, and everything that has arrived; what is for the lobby is kept.
    void poll() {
        room->poll();
        for (;;) {
            std::uint8_t buffer[max_wire + 1];
            Address from;
            const int size = room->receive_from(from, buffer, sizeof buffer);
            if (size <= 0) break;
            got.push_back({from, std::vector<std::uint8_t>(buffer, buffer + size)});
        }
    }
    bool inside() const { return room->status().phase == RoomPhase::inside; }
    struct Got {
        Address from;
        std::vector<std::uint8_t> bytes;
    };
    SteadyClock clock;
    UdpLink socket;
    std::unique_ptr<RoomLink> room;
    std::vector<Got> got;
};

template <class Reached> bool wait_for(std::vector<Game*> games, Reached reached, unsigned limit_ms) {
    const std::uint64_t end = now_ns() + limit_ms * 1'000'000ull;
    while (now_ns() < end) {
        for (Game* game : games) game->poll();
        if (reached()) return true;
        std::this_thread::sleep_for(std::chrono::microseconds(300));
    }
    return false;
}

std::vector<std::uint8_t> payload_of(unsigned serial, std::size_t size) {
    std::vector<std::uint8_t> bytes(size);
    for (std::size_t index = 0; index < size; ++index) bytes[index] = static_cast<std::uint8_t>(serial * 31 + index * 7 + 1);
    bytes[0] = 'T'; // never the lobby's magic: a probe would go around the server
    for (unsigned byte = 0; byte < 4; ++byte) bytes[4 + byte] = static_cast<std::uint8_t>(serial >> (8 * byte));
    return bytes;
}

struct Delays {
    std::uint64_t median = 0, percentile_99 = 0, largest = 0;
};
Delays summary_of(std::vector<std::uint64_t>& ns) {
    std::sort(ns.begin(), ns.end());
    return {ns[ns.size() / 2] / 1000, ns[ns.size() * 99 / 100] / 1000, ns.back() / 1000};
}

constexpr unsigned measured = 2000;
constexpr std::size_t measured_size = 100; // an input datagram of a session is about this large

void in_process() {
    SteadyClock clock;
    UdpLink server_socket;
    std::string error;
    check(server_socket.open("127.0.0.1:0", error), "the server's socket: " + error);
    const std::uint16_t port = server_socket.local_port();
    RoomServerConfig config;
    config.secret = {0x1234567u, 0x89ABCDEu, 0xF0123u, 0x456789u};
    RoomServer server(config, server_socket, clock);
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> wakeups{0};
    // The program's main loop: sleep on the socket for as long as the server's timers allow, then let it work.
    std::thread loop([&] {
        while (!stop.load()) {
            if (!server_socket.wait_readable(server.idle_ms())) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            wakeups.fetch_add(1);
            server.poll();
        }
    });

    // "Check the server" (RoomProbe): the server answers and no room is opened; a port where nothing listens gives no_answer.
    {
        const auto probe = [&](std::uint16_t to, std::uint64_t give_up_us) {
            UdpLink socket;
            check(socket.open("127.0.0.1:0", error), "a probe's socket: " + error);
            RoomProbeConfig probe_config;
            probe_config.server = loopback(to);
            probe_config.nonce = 0xD004;
            probe_config.repeat_us = 50'000;
            probe_config.give_up_us = give_up_us;
            RoomProbe asked(probe_config, socket, clock);
            const std::uint64_t end = now_ns() + 5'000'000'000ull;
            while (asked.status().result == RoomProbeResult::asking && now_ns() < end) {
                asked.poll();
                std::this_thread::sleep_for(std::chrono::microseconds(300));
            }
            return asked.status();
        };
        UdpLink silent; // open, and nobody reads it
        check(silent.open("127.0.0.1:0", error), "the silent socket: " + error);
        const RoomProbeStatus there = probe(port, 3'000'000), nobody = probe(silent.local_port(), 300'000);
        check(there.result == RoomProbeResult::reached && there.ping_ms >= 1, "the probe did not reach the server over UDP");
        check(nobody.result == RoomProbeResult::no_answer, "the probe of a port without a server did not end with no_answer");
        std::printf("probe: the server answered in %u ms; a silent port: no answer\n", static_cast<unsigned>(there.ping_ms));
    }

    Game a(port, 0xA001), b(port, 0xB002), c(port, 0xC003);
    a.room->create();
    check(wait_for({&a}, [&] { return a.inside(); }, 3000), "the creator did not get its room over UDP");
    const std::string code = a.room->status().code;
    b.room->join(code);
    c.room->join(code);
    check(wait_for({&a, &b, &c}, [&] { return b.inside() && c.inside(); }, 3000), "the joiners did not get into the room over UDP");
    check(wait_for({&a, &b, &c},
                   [&] {
                       const RoomTable table = a.room->status().table;
                       return table.present[0] && table.present[1] && table.present[2] && !table.present[3] && b.room->status().table == table && c.room->status().table == table &&
                              a.room->status().server_ping_ms != 0 && b.room->status().server_ping_ms != 0 && c.room->status().server_ping_ms != 0;
                   },
                   3000),
          "the three tables did not agree over UDP");
    Game* games[3] = {&a, &b, &c};
    const RoomTable table = a.room->status().table;
    for (unsigned k = 0; k < 3; ++k) {
        const RoomStatus status = games[k]->room->status();
        check(table.address[status.slot] == loopback(games[k]->socket.local_port()) && status.self == loopback(games[k]->socket.local_port()),
              "the server sees a game at another address than its socket's");
    }
    // Every pair, once each way.
    for (unsigned from = 0; from < 3; ++from)
        for (unsigned to = 0; to < 3; ++to) {
            if (from == to) continue;
            const std::vector<std::uint8_t> payload = payload_of(from * 4 + to, 300 + from * 10 + to);
            check(games[from]->room->send_to(loopback(games[to]->socket.local_port()), payload.data(), payload.size()), "send_to over UDP");
        }
    check(wait_for({&a, &b, &c}, [&] { return a.got.size() == 2 && b.got.size() == 2 && c.got.size() == 2; }, 3000), "not every pair's payload arrived over UDP");
    for (unsigned to = 0; to < 3; ++to)
        for (const Game::Got& got : games[to]->got) {
            unsigned from = 0;
            while (from < 3 && !(got.from == loopback(games[from]->socket.local_port()))) ++from;
            check(from < 3 && from != to && got.bytes == payload_of(from * 4 + to, 300 + from * 10 + to), "a payload arrived changed or from a wrong address over UDP");
        }
    // A 1200-byte payload: the largest envelope a socket carries.
    {
        const std::vector<std::uint8_t> payload = payload_of(77, max_datagram);
        b.got.clear();
        check(a.room->send_to(loopback(b.socket.local_port()), payload.data(), payload.size()), "send_to of 1200 bytes over UDP");
        check(wait_for({&a, &b, &c}, [&] { return b.got.size() == 1; }, 3000) && b.got[0].bytes == payload, "1200 bytes did not pass over UDP");
        b.got.clear();
    }

    // (a) straight between two sockets.
    std::vector<std::uint64_t> straight, through;
    {
        UdpLink x, y;
        check(x.open("127.0.0.1:0", error) && y.open("127.0.0.1:0", error), "sockets for the straight measurement: " + error);
        for (unsigned serial = 0; serial < measured; ++serial) {
            const std::vector<std::uint8_t> payload = payload_of(serial, measured_size);
            const std::uint64_t sent = now_ns();
            check(x.send_to(loopback(y.local_port()), payload.data(), payload.size()), "straight: send failed");
            std::uint8_t buffer[max_wire + 1];
            Address from;
            int size = 0;
            for (unsigned attempt = 0; attempt < 1000 && size == 0; ++attempt) {
                y.wait_readable(1);
                size = y.receive_from(from, buffer, sizeof buffer);
            }
            const std::uint64_t arrived = now_ns();
            check(size == static_cast<int>(payload.size()) && std::equal(payload.begin(), payload.end(), buffer) && from == loopback(x.local_port()),
                  "straight: datagram " + std::to_string(serial) + " was lost or changed");
            straight.push_back(arrived - sent);
            for (Game* game : games) game->poll(); // the room must not expire meanwhile
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }
    // (b) the same through the server: a's RoomLink wraps, the server's loop wakes and passes it on, b's RoomLink unwraps.
    // Paced at 1 ms: under the limit of 1000 FWD a second per member.
    const Address to_b = loopback(b.socket.local_port());
    for (unsigned serial = 0; serial < measured; ++serial) {
        const std::vector<std::uint8_t> payload = payload_of(serial, measured_size);
        const std::uint64_t sent = now_ns();
        check(a.room->send_to(to_b, payload.data(), payload.size()), "through the server: send failed");
        std::uint8_t buffer[max_wire + 1];
        Address from;
        int size = 0;
        for (unsigned attempt = 0; attempt < 1000 && size == 0; ++attempt) { // a STATE in between is used up inside and gives 0
            b.socket.wait_readable(1);
            size = b.room->receive_from(from, buffer, sizeof buffer);
        }
        const std::uint64_t arrived = now_ns();
        check(size == static_cast<int>(payload.size()) && std::equal(payload.begin(), payload.end(), buffer) && from == loopback(a.socket.local_port()),
              "through the server: datagram " + std::to_string(serial) + " was lost or changed");
        through.push_back(arrived - sent);
        a.room->poll();
        b.room->poll();
        c.poll();
        std::this_thread::sleep_for(std::chrono::microseconds(1000));
    }
    check(a.inside() && b.inside() && c.inside(), "a game dropped out of the room during the measurement");
    a.room->leave();
    b.room->leave();
    c.room->leave();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.store(true);
    loop.join();
    const RoomServerCounters counters = server.counters();
    check(counters.forwarded == 6 + 1 + measured && counters.rooms == 0 && counters.members == 0 && counters.rooms_opened == 1 && counters.members_joined == 3,
          "the server's counters after the run: forwarded " + std::to_string(counters.forwarded) + ", rooms " + std::to_string(counters.rooms));
    // Refused: only the second and third copy of each LEAVE, which find no member any more (and a KEEP that crossed one).
    check(counters.foreign == 0 && counters.bad_target == 0 && counters.limited == 0 && counters.bad_cookie == 0 && counters.refused <= 12, "the server refused datagrams of an orderly run");
    const Delays d_straight = summary_of(straight), d_through = summary_of(through);
    std::printf("in process: 3 games in room %s, server ping %u/%u/%u ms, every pair and 1200 bytes pass; the server woke %llu times and forwarded %llu datagrams\n",
                show_room_code(code).c_str(), a.room->status().server_ping_ms, b.room->status().server_ping_ms, c.room->status().server_ping_ms,
                static_cast<unsigned long long>(wakeups.load()), static_cast<unsigned long long>(counters.forwarded));
    std::printf("one-way delay of %u datagrams of %zu bytes, microseconds (not judged):\n", measured, measured_size);
    std::printf("  straight between two sockets:  median %llu, 99 %% %llu, max %llu\n", static_cast<unsigned long long>(d_straight.median),
                static_cast<unsigned long long>(d_straight.percentile_99), static_cast<unsigned long long>(d_straight.largest));
    std::printf("  through the server (FWD):      median %llu, 99 %% %llu, max %llu\n", static_cast<unsigned long long>(d_through.median),
                static_cast<unsigned long long>(d_through.percentile_99), static_cast<unsigned long long>(d_through.largest));
    std::printf("  the server adds (medians):     %lld\n", static_cast<long long>(d_through.median) - static_cast<long long>(d_straight.median));
}

#ifndef _WIN32
// The program, started with its output on a pipe.
struct Program {
    pid_t pid = -1;
    std::FILE* output = nullptr;
    std::string text;
    void start(const std::string& path, const std::vector<std::string>& arguments) {
        int ends[2];
        check(pipe(ends) == 0, "pipe()");
        pid = fork();
        check(pid >= 0, "fork()");
        if (pid == 0) {
            dup2(ends[1], STDOUT_FILENO);
            dup2(ends[1], STDERR_FILENO);
            close(ends[0]);
            close(ends[1]);
            std::vector<char*> argv;
            argv.push_back(const_cast<char*>(path.c_str()));
            for (const std::string& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
            argv.push_back(nullptr);
            execv(path.c_str(), argv.data());
            _exit(127);
        }
        close(ends[1]);
        output = fdopen(ends[0], "r");
        check(output != nullptr, "fdopen()");
    }
    bool line(std::string& out) {
        char buffer[1024];
        if (std::fgets(buffer, sizeof buffer, output) == nullptr) return false;
        out = buffer;
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        text += out + "\n";
        return true;
    }
    int finish() { // the rest of the output, then the exit code (-1: it did not exit by itself)
        std::string rest;
        while (line(rest)) {}
        std::fclose(output);
        int status = 0;
        check(waitpid(pid, &status, 0) == pid, "waitpid()");
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    bool said(const std::string& part) const { return text.find(part) != std::string::npos; }
};

void the_program(const std::string& path) {
    {
        Program help;
        help.start(path, {"--help"});
        check(help.finish() == 0 && help.said("--port N") && help.said("--max-rooms N") && help.said("--log FILE") && help.said("--summary-seconds N") && help.said("For tests"),
              "--help: exit code or text");
        Program wrong;
        wrong.start(path, {"--prot", "7480"});
        check(wrong.finish() == 2 && wrong.said("The option --prot is not known.") && wrong.said("Usage:"), "an unknown option: exit code or text");
        Program bad_number;
        bad_number.start(path, {"--max-rooms", "0"});
        check(bad_number.finish() == 2 && bad_number.said("from 1 to 4096"), "--max-rooms 0: exit code or text");
        Program no_value;
        no_value.start(path, {"--port"});
        check(no_value.finish() == 2 && no_value.said("needs a value"), "--port without a value: exit code or text");
        // A port that is taken: the socket's own message, exit code 1.
        UdpLink taken;
        std::string error;
        check(taken.open("0.0.0.0:0", error), "a socket to take a port: " + error);
        Program second;
        second.start(path, {"--port", std::to_string(taken.local_port())});
        check(second.finish() == 1 && !second.said("Listening"), "a port that is taken: exit code or text");
    }
    const std::string log_path = path + ".test.log"; // beside the program
    std::remove(log_path.c_str());
    Program program;
    program.start(path, {"--port", "0", "--test-code", "k7q2-m9xd", "--summary-seconds", "1", "--log", log_path});
    std::string line;
    unsigned port = 0;
    while (port == 0) {
        check(program.line(line), "the program ended before it listened:\n" + program.text);
        std::sscanf(line.c_str(), "Listening on UDP port %u.", &port);
    }
    check(port > 0 && port < 65536, "the program did not say its port");
    while (line.find("Stop it with Ctrl+C") == std::string::npos) check(program.line(line), "the program's opening lines are not complete:\n" + program.text);

    Game host(static_cast<std::uint16_t>(port), 0xD001), guest(static_cast<std::uint16_t>(port), 0xD002);
    host.room->create();
    check(wait_for({&host}, [&] { return host.inside(); }, 3000), "the program did not open a room");
    check(host.room->status().code == "K7Q2M9XD", "the program's first room has not the test code");
    guest.room->join("K7Q2M9XD");
    check(wait_for({&host, &guest}, [&] { return guest.inside() && host.room->status().table.present[1]; }, 3000), "the program did not let a second game in");
    const std::vector<std::uint8_t> there = payload_of(1, 200), back = payload_of(2, 900);
    check(host.room->send_to(loopback(guest.socket.local_port()), there.data(), there.size()) && guest.room->send_to(loopback(host.socket.local_port()), back.data(), back.size()),
          "send_to through the program");
    check(wait_for({&host, &guest}, [&] { return host.got.size() == 1 && guest.got.size() == 1; }, 3000) && guest.got[0].bytes == there && host.got[0].bytes == back,
          "the program did not pass the payloads on");
    check(wait_for({&host, &guest}, [] { return false; }, 1300) == false, ""); // long enough for a summary line; the games keep their room
    guest.room->leave();
    check(wait_for({&host, &guest}, [] { return false; }, 200) == false, "");
    check(kill(program.pid, SIGINT) == 0, "kill()");
    const int code = program.finish();
    std::printf("the program's output:\n");
    for (std::size_t begin = 0; begin < program.text.size();) {
        const std::size_t end = program.text.find('\n', begin);
        std::printf("  | %s\n", program.text.substr(begin, end - begin).c_str());
        begin = end + 1;
    }
    check(code == 0, "the program's exit code on SIGINT is " + std::to_string(code));
    for (const char* part : {"room protocol version 1", "Listening on UDP port ", "This PC's addresses: ", "Forward UDP ", "PUBLIC address of your router", "type 127.0.0.1 in the game",
                             "If a friend sees 'the server does not answer'", "Stop it with Ctrl+C.", "  room K7Q2-M9XD opened by 127.0.0.1:", "  room K7Q2-M9XD: player 2 joined from 127.0.0.1:",
                             "  rooms 1, players 2, datagrams forwarded 2 (0.0 MB), refused 0", "  room K7Q2-M9XD: player 2 left\n", "  in all: rooms 1, players 2, datagrams forwarded 2 (0.0 MB), refused 0",
                             "Stopped."})
        check(program.said(part), std::string("the program did not print: ") + part);
    // The log file holds the same lines.
    std::FILE* log = std::fopen(log_path.c_str(), "r");
    check(log != nullptr, "the log file was not written");
    std::string logged;
    char buffer[1024];
    while (std::fgets(buffer, sizeof buffer, log) != nullptr) logged += buffer;
    std::fclose(log);
    check(logged == program.text, "the log file differs from what was printed");
    std::remove(log_path.c_str());
    std::printf("the program: opening lines, a room for two games, payloads both ways, a summary line, exit code 0 on SIGINT, wrong options exit 2, a taken port exits 1, the log file equals the output\n");
}
#endif

} // namespace

int main(int argc, char** argv) {
    in_process();
#ifndef _WIN32
    if (argc > 1) the_program(argv[1]);
    else std::printf("the program: not started (give the path of sk2-relay-server as the argument)\n");
#else
    (void)argc;
    (void)argv;
    std::printf("the program: not started on Windows\n");
#endif
    std::printf("room udp tests passed\n");
    return 0;
}
