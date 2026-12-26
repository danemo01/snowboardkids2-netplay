// sk2-relay-server: the console program around sk2::net::RoomServer (include/sk2_net_room.hpp). No game, no ROM, no
// window: one UDP port on which players meet in rooms and through which their games talk when they cannot reach each other.
// It sleeps on the socket and passes a datagram on the moment it arrives; nothing else runs.
#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS // std::fopen for the log file: the Microsoft headers call it deprecated
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <signal.h>
#endif

#include "sk2_net.hpp"
#include "sk2_net_lobby.hpp"
#include "sk2_net_room.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace sk2::net;

std::atomic<bool> stop_requested{false};

#ifdef _WIN32
// Windows calls this on a thread of its own; the main loop notices within its sleep (a second at most).
BOOL WINAPI on_console_event(DWORD) {
    stop_requested.store(true);
    return TRUE;
}
void catch_stop() { SetConsoleCtrlHandler(on_console_event, TRUE); }
#else
extern "C" void on_stop_signal(int) { stop_requested.store(true); }
void catch_stop() {
    struct sigaction action;
    std::memset(&action, 0, sizeof action);
    action.sa_handler = on_stop_signal; // no SA_RESTART: the wait on the socket ends and the loop sees the flag at once
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
}
#endif

class SteadyClock final : public Clock {
public:
    std::uint64_t now_us() noexcept override {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
};

std::FILE* log_file = nullptr;

// Every line goes to the console and, with --log, to the file, and is written out at once: the owner reads it while it
// happens, and a log must be complete when the program is stopped hard.
void say(const std::string& line) {
    std::fputs(line.c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    if (log_file != nullptr) {
        std::fputs(line.c_str(), log_file);
        std::fputc('\n', log_file);
        std::fflush(log_file);
    }
}

std::string clock_time() {
    const std::time_t now = std::time(nullptr);
    std::tm parts{};
#ifdef _WIN32
    localtime_s(&parts, &now);
#else
    localtime_r(&now, &parts);
#endif
    char text[16];
    std::snprintf(text, sizeof text, "%02d:%02d:%02d", parts.tm_hour % 24, parts.tm_min % 60, parts.tm_sec % 62);
    return text;
}

std::string host_text(std::uint32_t host) {
    char text[20];
    std::snprintf(text, sizeof text, "%u.%u.%u.%u", static_cast<unsigned>(host >> 24), static_cast<unsigned>((host >> 16) & 0xFF),
                  static_cast<unsigned>((host >> 8) & 0xFF), static_cast<unsigned>(host & 0xFF));
    return text;
}

// A whole decimal number of `low`..`high`, nothing else.
bool parse_number(const char* text, unsigned long low, unsigned long high, unsigned long& out) {
    if (text == nullptr || *text == '\0' || std::strlen(text) > 9) return false;
    unsigned long value = 0;
    for (const char* at = text; *at != '\0'; ++at) {
        if (*at < '0' || *at > '9') return false;
        value = value * 10 + static_cast<unsigned long>(*at - '0');
    }
    if (value < low || value > high) return false;
    out = value;
    return true;
}

void usage() {
    std::puts("Usage: sk2-relay-server [options]\n"
              "  --port N             the UDP port to listen on (default 7480)\n"
              "  --max-rooms N        rooms at the same time, 1 to 4096 (default 64); a room holds up to 4 players\n"
              "  --log FILE           also append every line to FILE\n"
              "  --summary-seconds N  a summary line every N seconds while something changes (default 60; 0: none)\n"
              "  --help               this text\n"
              "For tests: --test-code CODE gives the first room that code; --port 0 takes any free port.");
    std::fflush(stdout);
}

int wrong(const std::string& sentence) {
    std::puts(sentence.c_str());
    usage();
    return 2;
}

struct Summary {
    unsigned rooms = 0, members = 0;
    std::uint64_t forwarded = 0, refused = 0;
    bool operator==(const Summary&) const = default;
};
Summary summary_of(const RoomServerCounters& counters) { return {counters.rooms, counters.members, counters.forwarded, counters.refused}; }

std::string megabytes(std::uint64_t bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / 1'000'000.0);
    return text;
}

} // namespace

int main(int argc, char** argv) {
    unsigned long port = room_default_port, max_rooms = 64, summary_seconds = 60;
    std::string log_path, test_code;
    for (int at = 1; at < argc; ++at) {
        const std::string option = argv[at];
        const char* value = at + 1 < argc ? argv[at + 1] : nullptr;
        if (option == "--help") {
            usage();
            return 0;
        }
        if (option != "--port" && option != "--max-rooms" && option != "--log" && option != "--summary-seconds" && option != "--test-code")
            return wrong("The option " + option + " is not known.");
        if (value == nullptr) return wrong("The option " + option + " needs a value after it.");
        ++at;
        if (option == "--port") {
            if (!parse_number(value, 0, 65535, port)) return wrong("The port must be a number from 1 to 65535.");
        } else if (option == "--max-rooms") {
            if (!parse_number(value, 1, 4096, max_rooms)) return wrong("The number of rooms must be from 1 to 4096.");
        } else if (option == "--summary-seconds") {
            if (!parse_number(value, 0, 86400, summary_seconds)) return wrong("The seconds between summary lines must be a number from 0 to 86400.");
        } else if (option == "--log") {
            log_path = value;
        } else {
            std::string code;
            if (!parse_room_code(value, code)) return wrong("A room code is 8 characters of " + std::string(room_code_alphabet) + ".");
            test_code = code;
        }
    }
    if (!log_path.empty()) {
        log_file = std::fopen(log_path.c_str(), "a");
        if (log_file == nullptr) {
            std::printf("The log file %s cannot be written.\n", log_path.c_str());
            return 1;
        }
    }

    UdpLink link;
    std::string error;
    if (!link.open(("0.0.0.0:" + std::to_string(port)).c_str(), error)) {
        say(error);
        return 1;
    }
    const unsigned bound = link.local_port();

    say("sk2-relay-server: Snowboard Kids 2 netplay rooms, room protocol version " + std::to_string(room_version) + ".");
    say("Listening on UDP port " + std::to_string(bound) + ".");
    std::vector<std::uint32_t> found;
    std::uint32_t route = 0;
    local_ipv4(found, route);
    std::string addresses, first_plain;
    for (const std::uint32_t host : lobby_address_order(found, route)) {
        addresses += (addresses.empty() ? "" : ", ") + host_text(host) + (is_tailscale(host) ? " (Tailscale)" : "");
        if (!is_tailscale(host) && first_plain.empty()) first_plain = host_text(host);
    }
    say("This PC's addresses: " + (addresses.empty() ? std::string("none found") : addresses) + ".");
    say("Forward UDP " + std::to_string(bound) + " on your router to this PC" + (first_plain.empty() ? std::string() : " (" + first_plain + ")") + ".");
    say("Your friends type the PUBLIC address of your router (this program cannot know it; a site like \"what is my IP\" shows it), or your dynamic-DNS name.");
    say("You yourself, playing on this PC, type 127.0.0.1 in the game.");
    say("If a friend sees 'the server does not answer': check the port forward, the firewall, that he typed your PUBLIC address, and whether your internet "
        "provider gives you a shared address (then a forward cannot work).");
    say("Allow this program in the firewall if Windows asks. Stop it with Ctrl+C.");

    RoomServerConfig config;
    config.max_rooms = static_cast<unsigned>(max_rooms);
    config.test_code = test_code;
    {
        std::random_device random; // cookies, room codes and member tokens must not be guessable from an earlier run
        for (std::uint32_t& word : config.secret) word = static_cast<std::uint32_t>(random());
        if (config.secret == std::array<std::uint32_t, 4>{}) config.secret[0] = 1;
    }
    SteadyClock clock;
    RoomServer server(config, link, clock);
    server.on_event([](const RoomEvent& event) {
        const std::string kind = event.kind;
        const std::string room = clock_time() + "  room " + show_room_code(event.code);
        const std::string player = ": player " + std::to_string(event.slot + 1);
        if (kind == "room opened") say(room + " opened " + event.text);
        else if (kind == "room closed") say(room + " closed (" + event.text + ")");
        else if (kind == "player joined") say(room + player + " joined " + event.text);
        else if (kind == "player moved") say(room + player + " moved " + event.text);
        else if (kind == "player left") say(room + player + " left" + (event.text.empty() ? std::string() : " (" + event.text + ")"));
        else if (kind == "game started") say(room + ": the game started " + event.text);
        else say(room + ": " + kind + " " + event.text);
    });

    catch_stop();
    Summary last = summary_of(server.counters());
    std::uint64_t next_summary_us = clock.now_us() + summary_seconds * 1'000'000ull;
    while (!stop_requested.load()) {
        // The socket is the only thing to wait for; the server says how long its own timers allow. A wait that fails (a
        // signal, a socket in trouble) must not spin.
        if (!link.wait_readable(server.idle_ms()) && !stop_requested.load()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        server.poll();
        if (summary_seconds != 0 && clock.now_us() >= next_summary_us) {
            next_summary_us = clock.now_us() + summary_seconds * 1'000'000ull;
            const RoomServerCounters counters = server.counters();
            if (!(summary_of(counters) == last)) {
                last = summary_of(counters);
                say(clock_time() + "  rooms " + std::to_string(counters.rooms) + ", players " + std::to_string(counters.members) + ", datagrams forwarded " +
                    std::to_string(counters.forwarded) + " (" + megabytes(counters.forwarded_bytes) + "), refused " + std::to_string(counters.refused));
            }
        }
    }
    const RoomServerCounters counters = server.counters();
    say(clock_time() + "  in all: rooms " + std::to_string(counters.rooms_opened) + ", players " + std::to_string(counters.members_joined) + ", datagrams forwarded " +
        std::to_string(counters.forwarded) + " (" + megabytes(counters.forwarded_bytes) + "), refused " + std::to_string(counters.refused));
    say("Stopped.");
    if (log_file != nullptr) std::fclose(log_file);
    return 0;
}
