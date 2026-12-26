#include "sk2_netplay.h"

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#else
#  include <arpa/inet.h>
#  include <dirent.h>
#  include <fcntl.h>
#  include <ifaddrs.h>
#  include <netinet/in.h>
#  include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32 // as src/main/main.cpp includes it
#  include "SDL.h"
#else
#  include "SDL2/SDL.h"
#endif

#include "json/json.hpp"

#include "sk2_determinism_bridge.hpp"
#include "sk2_net_lobby.hpp"
#include "sk2_net_room.hpp"
#include "sk2_netplay_defaults.hpp"
#include "sk2_rollback.hpp"
#include "sk2_session_pins.hpp"
#include "sk2_view.hpp"

#include "core/ui_context.h"
#include "elements/ui_button.h"
#include "elements/ui_element.h"
#include "elements/ui_label.h"
#include "elements/ui_text_input.h"
#include "librecomp/game.hpp"
#include "recompui/config.h"
#include "recompui/recompui.h"
#include "ultramodern/ultramodern.hpp"
#include "util/file.h"

extern SDL_Window* window; // src/main/main.cpp

namespace sk2::netplay {
namespace {

constexpr unsigned default_port = 7000;
constexpr std::size_t max_lines = 10, button_count = 5;
// Presses that are not one of the row's buttons: the Copy button beside the host's address, and Enter in the text field.
constexpr std::size_t press_copy = button_count, press_submit = button_count + 1;
constexpr int delay_auto = -1; // the input delay is left to the host's lobby (net::lobby_delay_auto)

class SteadyClock final : public net::Clock {
public:
    std::uint64_t now_us() noexcept override {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
};

// host, join: a direct lobby, by the host's address. server: the relay server's address is asked for; server_host,
// server_join: a lobby in a room of that server (include/sk2_net_room.hpp).
enum class Screen { closed, choose, host, join, server, server_host, server_join };

// What the screen shows; drawn only when it changes.
struct Content {
    std::string title;
    std::string address_intro; // the line above it; empty: "Tell the other players this address:"
    std::string address;     // the host's address (or the room code) to tell the others: shown large with the Copy button (empty: none)
    std::string copy_button; // the text of that button
    std::string small_text;  // a smaller line under it (not `small`: the Windows headers define that word as a macro)
    std::vector<std::string> lines;
    std::string field_label; // empty: no text field
    std::string error;
    std::array<std::string, button_count> buttons; // empty: hidden
    std::array<bool, button_count> enabled{true, true, true, true, true};
    bool operator==(const Content&) const = default;
};

struct State {
    bool netplay = false;
    std::filesystem::path run;
    std::vector<std::string> arguments;    // of this program, for a restart
    std::vector<std::string> set_names;    // environment variables prepare_process() set
    std::u8string game_id;
    std::string mod_game_id;

    // Remembered between runs (netplay.json in the app folder).
    std::string last_host;
    std::string last_server;               // the relay server's address or name, as typed; empty: the package's is used
    std::string package_server;            // netplay-defaults.json beside the game: the server this copy came with (never saved)
    std::string last_code;                 // the room code as typed, while the server has not taken it: shown again to be corrected
    unsigned port = default_port;
    int input_delay = delay_auto;          // the host's choice: delay_auto or 1..4 frames
    bool own_view = true;                  // this machine shows its own player's pane, not the split screen (local; not identity)
    bool view_from_environment = false;    // SK2_VIEW was given: it decides, the remembered choice is not read
    std::string last_role;                 // "host" | "join": what the player did last
    std::uint8_t test_block = 0;           // SK2_NET_TEST_BLOCK: roster members this program has "no network path" to (a test hook)
    std::uint8_t test_platform = 0;        // SK2_LOBBY_TEST_PLATFORM: the lobby is told another build, of that platform (a test hook)

    SteadyClock clock;
    std::unique_ptr<net::UdpLink> link;
    std::unique_ptr<net::Lobby> lobby;
    // Through a relay server: the room's link sits between the lobby and the socket (declared after both: it goes first).
    std::unique_ptr<net::RoomLink> room;
    std::unique_ptr<net::RoomProbe> probe; // "Check the server" is asking (on `link`; declared after it: it goes first)
    std::string server_checked;            // what the last check found, when it reached the server: said on the server screen
    net::Address server;                   // the server's address, looked up
    std::string server_text;               // as the player typed it
    bool room_host = false;                // this game created the room
    // A name is looked up by a thread of its own (a name server can take seconds; the screen must not stand): what it found.
    struct Lookup {
        std::mutex lock;
        bool done = false, ok = false;
        net::Address address;
        std::string error;
    };
    std::shared_ptr<Lookup> lookup;
    int lookup_then = 0;                   // what follows the answer: 1 host a game, 2 join a game, 3 check the server
    Screen screen = Screen::closed;
    std::string error;
    bool game_started = false;
    std::chrono::steady_clock::time_point started_seen{};
    bool start_seen = false;
    // Host: a game of another lobby version asked to join (LobbyStatus::other_versions grew): said for a quarter of a minute.
    std::uint64_t other_versions_seen = 0;
    std::chrono::steady_clock::time_point other_version_at;
    bool other_version_shown = false;
    bool starting_shown = false;           // the "Starting the game" panel is up: until the session has left its prologue
    std::chrono::steady_clock::time_point starting_since{}, starting_checked{};

    // The screen.
    recompui::ContextId context = recompui::ContextId::null();
    recompui::Label* title = nullptr;
    recompui::Label* address_intro = nullptr;
    recompui::Element* address_row = nullptr;
    recompui::Label* address_label = nullptr;
    recompui::Button* copy_button = nullptr;
    recompui::Label* small_label = nullptr;
    std::array<recompui::Label*, max_lines> lines{};
    recompui::Element* field_row = nullptr;
    recompui::Label* field_label = nullptr;
    recompui::TextInput* field = nullptr;
    recompui::Label* error_label = nullptr;
    std::array<recompui::Button*, button_count> buttons{};
    bool shown = false, opened_once = false;
    Content drawn;
    std::string field_text; // what the player typed (kept by the text input's callback)
    Screen field_screen = Screen::closed;
    Screen focused_screen = Screen::closed; // the screen whose first control got the focus

    // This PC's addresses (read again every two seconds while the host screen shows them), the one the screen tells, and
    // when it was last copied.
    std::vector<std::pair<std::string, bool>> addresses;
    std::chrono::steady_clock::time_point addresses_at{}, copied_at{};
    bool addresses_read = false, copied = false;
    std::string shown_address;

    // Automation (SK2_LOBBY_AUTO, SK2_LOBBY_PORT, SK2_LOBBY_TAPE, SK2_LOBBY_PROLOGUE): the same actions as the buttons.
    std::string auto_mode, auto_address, auto_server, auto_code;
    unsigned auto_players = 0;
    bool auto_begun = false, auto_started = false, auto_joined = false, auto_ready = false;
    std::chrono::steady_clock::time_point auto_ready_since; // the automatic host: since when everything is there to start
    std::filesystem::path test_tape;
    // The host's way to Battle: "battle+" with every course and board unlocked (sk2_prologue.hpp), "battle" as a fresh save
    // has it (SK2_LOBBY_PROLOGUE=battle: tests, and tapes written for that way).
    std::string prologue_route = "battle+";

    std::string status_written;
    std::atomic<bool> launcher_up{false}; // the UI exists and the launcher has been updated once: a screen may be created
    std::atomic<bool> rom_ready{false};   // the launcher says that a valid ROM is stored (at its start, or after "Select ROM")
    std::chrono::steady_clock::time_point composed_at{};
    bool dirty = true;                     // something the screen shows may have changed: compose it now

    // What the UI thread hands to the main thread. The buttons', the text field's and the launcher's callbacks run on the UI
    // thread; the lobby, its socket and everything else here belong to the main thread (update()).
    std::mutex ui_lock;
    std::vector<std::size_t> presses;      // the buttons pressed, in order
    std::string typed;                     // the text of the field
    std::atomic<int> launcher_request{0};  // 1: the launcher's Netplay entry, 2: its Single player entry
} N;

const char* environment(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' ? value : nullptr;
}
void set_environment(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}
void unset_environment(const char* name) {
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}
// Sets a variable the session needs unless the player (or a test) set it already; remembers it for a restart.
void default_environment(const char* name, const std::string& value) {
    if (environment(name) != nullptr) return;
    set_environment(name, value);
    N.set_names.emplace_back(name);
}

std::filesystem::path settings_file() { return recompui::file::get_app_folder_path() / "netplay.json"; }
// The server this copy of the game came with (include/sk2_netplay_defaults.hpp): read where assets/ is, never written.
void load_package_server() {
    std::ifstream in(recompui::file::get_program_path() / "netplay-defaults.json");
    if (!in) return;
    N.package_server = packaged_server(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
}
void load_settings() {
    load_package_server();
    try {
        std::ifstream in(settings_file());
        if (!in) return;
        const auto json = nlohmann::json::parse(in);
        if (json.contains("host_address") && json["host_address"].is_string()) N.last_host = json["host_address"].get<std::string>().substr(0, 32);
        if (json.contains("server_address") && json["server_address"].is_string()) N.last_server = json["server_address"].get<std::string>().substr(0, 80);
        if (json.contains("port") && json["port"].is_number_unsigned() && json["port"].get<unsigned>() >= 1 && json["port"].get<unsigned>() <= 65535)
            N.port = json["port"].get<unsigned>();
        if (json.contains("input_delay")) { // "auto", or a number of frames
            const auto& delay = json["input_delay"];
            if (delay.is_string() && delay.get<std::string>() == "auto") N.input_delay = delay_auto;
            else if (delay.is_number_unsigned() && delay.get<unsigned>() >= 1 && delay.get<unsigned>() <= 4) N.input_delay = static_cast<int>(delay.get<unsigned>());
        }
        if (!N.view_from_environment && json.contains("view") && json["view"].is_string()) N.own_view = json["view"].get<std::string>() != "split";
        if (json.contains("last_role") && json["last_role"].is_string()) N.last_role = json["last_role"].get<std::string>().substr(0, 8);
    } catch (const std::exception&) { // a damaged file is as good as none
    }
}
void save_settings() {
    try {
        nlohmann::json json = {{"host_address", N.last_host}, {"server_address", N.last_server}, {"port", N.port}, {"view", N.own_view ? "own" : "split"}, {"last_role", N.last_role}};
        if (N.input_delay == delay_auto) json["input_delay"] = "auto";
        else json["input_delay"] = N.input_delay;
        std::ofstream out(settings_file(), std::ios::trunc);
        out << json.dump(1) << '\n';
    } catch (const std::exception&) {
    }
}

// The IPv4 addresses of this machine (text, is it Tailscale's) in the order the host shows them (net::lobby_address_order): the
// first is the one to tell the other players. For that order the address of the adapter the default route leaves by is asked
// for: a UDP socket is "connected" to an address of the documentation range, which sends nothing, and tells its own address.
std::vector<std::pair<std::string, bool>> local_addresses() {
    std::vector<std::uint32_t> found;
    std::uint32_t route = 0;
    sockaddr_in elsewhere{}, own{};
    elsewhere.sin_family = AF_INET;
    elsewhere.sin_port = htons(9);
    elsewhere.sin_addr.s_addr = htonl((192u << 24) | (2u << 8) | 1u); // 192.0.2.1
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) == 0) {
        char name[256] = "";
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* list = nullptr;
        if (gethostname(name, sizeof name) == 0 && getaddrinfo(name, nullptr, &hints, &list) == 0) {
            for (const addrinfo* at = list; at != nullptr; at = at->ai_next)
                if (at->ai_family == AF_INET && at->ai_addr != nullptr)
                    found.push_back(ntohl(reinterpret_cast<const sockaddr_in*>(at->ai_addr)->sin_addr.s_addr));
            freeaddrinfo(list);
        }
        const SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (probe != INVALID_SOCKET) {
            int length = sizeof own;
            if (connect(probe, reinterpret_cast<const sockaddr*>(&elsewhere), sizeof elsewhere) == 0 &&
                getsockname(probe, reinterpret_cast<sockaddr*>(&own), &length) == 0)
                route = ntohl(own.sin_addr.s_addr);
            closesocket(probe);
        }
        WSACleanup();
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (const ifaddrs* at = list; at != nullptr; at = at->ifa_next)
            if (at->ifa_addr != nullptr && at->ifa_addr->sa_family == AF_INET)
                found.push_back(ntohl(reinterpret_cast<const sockaddr_in*>(at->ifa_addr)->sin_addr.s_addr));
        freeifaddrs(list);
    }
    const int probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (probe >= 0) {
        socklen_t length = sizeof own;
        if (connect(probe, reinterpret_cast<const sockaddr*>(&elsewhere), sizeof elsewhere) == 0 &&
            getsockname(probe, reinterpret_cast<sockaddr*>(&own), &length) == 0)
            route = ntohl(own.sin_addr.s_addr);
        close(probe);
    }
#endif
    std::vector<std::pair<std::string, bool>> out;
    for (const std::uint32_t host : net::lobby_address_order(std::move(found), route)) {
        const std::string text = net::to_text(net::Address{host, 1});
        out.emplace_back(text.substr(0, text.rfind(':')), net::is_tailscale(host));
    }
    return out;
}

const std::vector<std::pair<std::string, bool>>& known_addresses() {
    const auto now = std::chrono::steady_clock::now();
    if (!N.addresses_read || now - N.addresses_at >= std::chrono::seconds(2)) {
        N.addresses = local_addresses();
        N.addresses_at = now;
        N.addresses_read = true;
    }
    return N.addresses;
}

std::string capital(std::string text) {
    if (!text.empty() && text[0] >= 'a' && text[0] <= 'z') text[0] = static_cast<char>(text[0] - 'a' + 'A');
    return text;
}

void close_lobby() {
    N.lobby.reset();
    N.room.reset();
    N.probe.reset();
    N.server_checked.clear();
    N.link.reset();
    N.lookup.reset(); // a lookup that is still running finishes into its own block, which nobody reads any more
    N.lookup_then = 0;
    N.start_seen = false;
    N.other_versions_seen = 0;
    N.other_version_shown = false;
}

// No session without the player's ROM: the game cannot boot without it, and the others would wait for this player until
// their time runs out. A valid ROM is stored when the runtime found one at the start of the program (recomp::is_rom_valid)
// or the launcher's "Select ROM" has just stored one (set_rom_ready()).
bool rom_ready() { return N.rom_ready.load(std::memory_order_acquire) || recomp::is_rom_valid(N.game_id); }
const char* const no_rom_text = "Select your ROM first: no ROM is stored for this game. Choose Back, then Select ROM in the launcher, then Netplay.";
bool refuse_without_rom() {
    if (rom_ready()) return false;
    N.error = no_rom_text;
    return true;
}

std::uint8_t delay_setting() { return N.input_delay == delay_auto ? net::lobby_delay_auto : static_cast<std::uint8_t>(N.input_delay); }

// What every lobby of this program is made with. The build is a digest of what a strict session compares as "the
// executable" (sk2::rollback::executable_item), so that the lobby calls two games one build exactly when the session would;
// the host's START then decides for everybody whether the session compares it (LobbyStart::any_build).
net::LobbyConfig lobby_config(bool room) {
    net::LobbyConfig config;
    config.nonce = static_cast<std::uint32_t>(std::random_device{}()) | 1u;
    config.test_block = N.test_block;
    config.room = room;
    try {
        std::string hash, version;
        sk2::determinism::build_identity(hash, version);
        config.build = net::lobby_build_of(sk2::rollback::executable_item(hash, version));
    } catch (const std::exception&) {
        config.build = 0; // the program file cannot be read: a strict session would stop on the same thing, with its message
    }
    // The developer's override: one program with it makes the START say "any build" for all.
    const char* allow = environment("SK2_INPUT_ALLOW_BUILD_DIFFERENCE");
    config.any_build = allow != nullptr && allow[0] == '1' && allow[1] == '\0';
    if (N.test_platform != net::lobby_platform_unknown) { // SK2_LOBBY_TEST_PLATFORM: report another build, of that platform
        config.platform = N.test_platform;
        config.build ^= 0x5555555555555555ull;
    }
    return config;
}

// ---- the actions: what the buttons do, and the automation with them ----------------------------------------------------------
void action_host(const std::string& port_text) {
    if (refuse_without_rom()) return;
    N.error.clear();
    close_lobby();
    N.screen = Screen::host;
    if (!port_text.empty()) {
        char* end = nullptr;
        const unsigned long value = std::strtoul(port_text.c_str(), &end, 10);
        if (end == port_text.c_str() || *end != '\0' || value < 1 || value > 65535) {
            N.error = "The port must be a number from 1 to 65535.";
            return;
        }
        N.port = static_cast<unsigned>(value);
    }
    auto link = std::make_unique<net::UdpLink>();
    std::string why;
    if (!link->open(("0.0.0.0:" + std::to_string(N.port)).c_str(), why)) {
        N.error = capital(why) + ".";
        return;
    }
    N.link = std::move(link);
    N.lobby = std::make_unique<net::Lobby>(lobby_config(false), *N.link, N.clock);
    N.lobby->host(delay_setting());
    N.last_role = "host";
    save_settings();
}

void action_join(const std::string& address_text) {
    if (refuse_without_rom()) return;
    N.error.clear();
    close_lobby();
    N.screen = Screen::join;
    // Typed or pasted: blanks and a line end around the address do not count; the port may be left out.
    net::Address host;
    std::string address;
    if (!net::parse_typed_address(address_text, static_cast<std::uint16_t>(default_port), host, &address)) {
        N.error = address.empty() ? "Type or paste the host's address first." :
                                    "\"" + address.substr(0, 40) + "\" is not an address. It looks like 100.64.0.5:7000 (\":7000\" may be left out).";
        return;
    }
    auto link = std::make_unique<net::UdpLink>();
    std::string why;
    if (!link->open("0.0.0.0:0", why)) {
        N.error = capital(why) + ".";
        return;
    }
    N.link = std::move(link);
    N.lobby = std::make_unique<net::Lobby>(lobby_config(false), *N.link, N.clock);
    N.lobby->join(host);
    N.last_host = address;
    N.last_role = "join";
    save_settings();
}

// ---- through a relay server -------------------------------------------------------------------------------------------------
// The server's address is looked up first, by a thread of its own; follow_room() goes on when the answer is there.
void action_server(const std::string& text, int then) {
    if (refuse_without_rom()) return;
    N.error.clear();
    close_lobby();
    N.screen = Screen::server;
    std::string typed = tidy_server(text);
    if (typed.empty()) typed = N.package_server; // an empty field: the server this copy came with
    if (typed.empty()) {
        N.error = "Type the server's address first: numbers like 203.0.113.5, or a name.";
        return;
    }
    N.server_text = typed;
    N.last_server = remembered_server(typed, N.package_server);
    save_settings();
    auto lookup = std::make_shared<State::Lookup>();
    N.lookup = lookup;
    N.lookup_then = then;
    std::thread([lookup, typed] {
        net::Address address;
        std::string why;
        const bool ok = net::resolve_address(typed, net::room_default_port, address, why);
        std::lock_guard guard(lookup->lock);
        lookup->ok = ok;
        lookup->address = address;
        lookup->error = why;
        lookup->done = true;
    }).detach();
}

// The socket, and the room's link on it. False with N.error set.
bool open_room_link() {
    auto link = std::make_unique<net::UdpLink>();
    std::string why;
    if (!link->open("0.0.0.0:0", why)) {
        N.error = capital(why) + ".";
        return false;
    }
    net::RoomLinkConfig config;
    config.server = N.server;
    config.nonce = static_cast<std::uint32_t>(std::random_device{}()) | 1u;
    N.link = std::move(link);
    N.room = std::make_unique<net::RoomLink>(config, *N.link, N.clock);
    return true;
}

// "Check the server": asks whether a relay server answers at the address, without opening a room. follow_room() says what
// came of it, on the server screen, where the address can still be changed.
void action_server_check() {
    auto link = std::make_unique<net::UdpLink>();
    std::string why;
    if (!link->open("0.0.0.0:0", why)) {
        N.error = capital(why) + ".";
        return;
    }
    net::RoomProbeConfig config;
    config.server = N.server;
    config.nonce = static_cast<std::uint32_t>(std::random_device{}()) | 1u;
    N.link = std::move(link);
    N.probe = std::make_unique<net::RoomProbe>(config, *N.link, N.clock);
}

void action_room_host() {
    N.error.clear();
    N.lobby.reset();
    N.room.reset();
    N.link.reset();
    N.room_host = true;
    if (!open_room_link()) { N.screen = Screen::server; return; }
    N.screen = Screen::server_host;
    N.room->create();
    N.last_role = "server-host";
    save_settings();
}

void action_room_join(const std::string& code_text) {
    N.error.clear();
    N.lobby.reset();
    N.room.reset();
    N.link.reset();
    N.screen = Screen::server_join;
    N.room_host = false;
    // Typed or pasted: small letters, blanks and the dash do not count.
    std::string code, shown;
    if (!net::parse_room_code(code_text, code, &shown)) {
        N.error = shown.empty() ? "Type or paste the room code the host's game shows first." :
                                  "\"" + shown.substr(0, 20) + "\" is not a room code. It looks like K7Q2-M9XD.";
        return;
    }
    if (!open_room_link()) return;
    N.room->join(code);
    N.last_code = code_text.substr(0, 40);
    N.last_role = "server-join";
    save_settings();
}

// What a room's end says to the player.
std::string room_error(const net::RoomStatus& status) {
    switch (status.reason) {
        case net::RoomReason::left: return {};
        case net::RoomReason::no_answer:
            return "The server at " + N.server_text + " does not answer. Check the address, and that the server is running and its port is forwarded.";
        case net::RoomReason::no_room: return "There is no room with that code on that server. Codes end when the host leaves or the game starts.";
        case net::RoomReason::full: return "That room is full (4 players).";
        case net::RoomReason::started: return "That game has started already.";
        case net::RoomReason::server_full: return "The server has no free room.";
        case net::RoomReason::busy: return "The server asks to wait a moment (too many requests from this address).";
        case net::RoomReason::version:
            return "This game and the server are different versions (room protocol " + std::to_string(net::room_version) + " here, " +
                   std::to_string(status.server_version) + " there).";
        case net::RoomReason::lost: return "The server no longer answers. The room is gone.";
        case net::RoomReason::closed: return N.room_host ? "The server closed the room." : "The host closed the room.";
        default: return capital(net::room_reason_text(status.reason)) + ".";
    }
}

void action_start() {
    if (!N.lobby) return;
    if (refuse_without_rom()) return;
    const auto status = N.lobby->status();
    if (status.role != net::LobbyRole::host || status.phase != net::LobbyPhase::open || status.members < 2) return;
    // The pins go by the number of players, so that every machine can show its own pane as a 16:9 picture (sk2_session_pins.hpp).
    net::LobbyStart start;
    const auto pins = sk2::session_pins::netplay(status.members);
    start.pin_aspect = pins.aspect;
    start.pin_hud = pins.hud;
    start.pin_split = pins.split;
    start.prologue = N.prologue_route + ":" + std::to_string(status.members);
    if (!N.lobby->start(start)) {
        N.error = "The game could not be started.";
        return;
    }
    if (N.room) N.room->lock(); // the server lets nobody else into the room from now on
}

void action_input_delay() { // Auto, 1, 2, 3, 4, Auto, ...
    N.input_delay = N.input_delay == delay_auto ? 1 : N.input_delay >= 4 ? delay_auto : N.input_delay + 1;
    if (N.lobby) N.lobby->set_input_delay(delay_setting());
    save_settings();
}

void action_view() { // this machine's own choice: nobody else is told
    N.own_view = !N.own_view;
    save_settings();
}

void action_copy() { // the address (or the room code) the host screen tells, to the clipboard
    if (N.shown_address.empty()) return;
    if (SDL_SetClipboardText(N.shown_address.c_str()) != 0) {
        N.error = std::string("It could not be copied: ") + SDL_GetError() + ".";
        return;
    }
    N.error.clear();
    N.copied = true;
    N.copied_at = std::chrono::steady_clock::now();
}

void action_cancel() {
    const bool through_server = N.screen == Screen::server_host || N.screen == Screen::server_join;
    if (N.lobby) N.lobby->leave();
    if (N.room) N.room->leave();
    close_lobby();
    N.error.clear();
    N.screen = through_server ? Screen::server : Screen::choose;
}

void create_screen();
void draw(const Content& content);

// The lobby has agreed on a session: configure it, give it the socket, start the game as the launcher does.
void begin_session() {
    // Never without the ROM (the lobby cannot be entered without one, so this is the last line of defence): this game leaves
    // instead of starting. The others are not told by the lobby (it has no message for that after a start): their sessions
    // give up waiting for this player after the connect timeout.
    if (!rom_ready()) {
        if (N.room) N.room->leave();
        close_lobby();
        N.error = no_rom_text;
        N.screen = Screen::choose;
        return;
    }
    const net::LobbyStart start = N.lobby->start_message();
    const unsigned self = N.lobby->status().self;
    const std::uint16_t port = N.link->local_port();
    // A lobby in a room: this member's seat on the relay server. The lobby's endpoint numbers close up when somebody leaves
    // and the server's slots do not: each endpoint is found in the room's table by its address.
    sk2::rollback::RoomSeat seat;
    bool seated = true;
    if (N.room) {
        const net::RoomStatus room = N.room->status();
        seat.server = net::to_text(N.server);
        seat.token = N.room->token();
        for (unsigned k = 0; k < start.members && seated; ++k) {
            unsigned slot = net::room_slots;
            if (k == self) slot = room.slot;
            else
                for (unsigned s = 0; s < net::room_slots && slot == net::room_slots; ++s)
                    if (room.table.present[s] && room.table.address[s] == start.address[k]) slot = s;
            seated = slot < net::room_slots;
            if (seated) seat.slot[k] = static_cast<std::uint8_t>(slot);
        }
    }
    try {
        if (!seated) throw std::runtime_error("a player left the room while the game was starting");
        sk2::session_pins::set(sk2::session_pins::parse(start.pin_aspect.c_str(), start.pin_hud.c_str(), start.pin_split.c_str()));
        // The view is this machine's own choice with 3 or 4 players. With 2 it is always the own pane: there the split picture
        // is two 16:9 panes side by side (32:9), which a window shows squeezed. SK2_VIEW, when given, decides in every case.
        // (sk2_view.hpp; the port of the own pane is the one this machine plays.)
        sk2::view::Settings view = sk2::view::get();
        const bool own = N.own_view || (start.members == 2 && !N.view_from_environment);
        view.mode = own ? sk2::view::Mode::own : sk2::view::Mode::split;
        sk2::view::set(view);
        auto settings = sk2::rollback::settings_for_lobby(start, self, port, N.run, N.test_tape, N.room ? &seat : nullptr);
        settings.net.test_block = N.test_block; // the test hook stays in place for the session's own datagrams
        {
            std::ofstream out(N.run / "session-env.txt", std::ios::trunc); // the same session, for a command line
            for (const auto& [name, value] : sk2::rollback::lobby_environment(start, self, port, N.run, N.test_tape)) out << name << '=' << value << '\n';
            out << "SK2_SESSION_ASPECT=" << start.pin_aspect << "\nSK2_SESSION_HUD_ASPECT=" << start.pin_hud << "\nSK2_SESSION_2P_SPLIT=" << start.pin_split << '\n';
            if (N.room) out << "# This session ran through the relay server at " << seat.server << ": the routes above are pairs through that server, and it\n"
                               "# cannot be repeated from a command line (a seat in a room exists only while the room does).\n";
        }
        N.lobby.reset();
        N.room.reset(); // the session's own link takes its place on the socket; the room on the server stays (no LEAVE)
        sk2::rollback::adopt_link(std::move(N.link));
        sk2::rollback::configure(settings);
    } catch (const std::exception& failure) {
        close_lobby();
        N.error = capital(failure.what()) + ".";
        N.screen = Screen::choose;
        return;
    }
    N.game_started = true;
    N.screen = Screen::closed;
    recompui::update_game_mod_id(N.mod_game_id);
    recomp::start_game(N.game_id, {});
    recompui::hide_all_contexts();
    // The scripted way to the Battle menu takes a few seconds in which the game presents no picture: this panel is what stays
    // on the screen for them. update() takes it away when the session has left the prologue.
    Content starting;
    starting.title = "Netplay";
    starting.lines = {"Starting the game...", "Getting to the Battle menu takes a few seconds."};
    if (N.context == recompui::ContextId::null()) create_screen();
    draw(starting);
    N.drawn = starting;
    recompui::show_context(N.context, "");
    N.shown = true;
    N.starting_shown = true;
    N.starting_since = N.starting_checked = std::chrono::steady_clock::now();
}

// ---- the screen --------------------------------------------------------------------------------------------------------------
void press(std::size_t button) {
    if (button == press_copy) { action_copy(); return; }
    if (button == press_submit) { // Enter in the text field: the screen's first button (Open, Connect)
        if (N.lobby || N.room || (N.screen != Screen::host && N.screen != Screen::join && N.screen != Screen::server_join)) return;
        button = 0;
    }
    switch (N.screen) {
        case Screen::choose:
            if (button == 0) action_host({});
            else if (button == 1) { N.error.clear(); close_lobby(); N.screen = Screen::join; }
            else if (button == 2) { N.error.clear(); close_lobby(); N.screen = Screen::server; }
            else if (button == 3) { recompui::update_game_mod_id(N.mod_game_id); recompui::config::set_tab(recompui::config::controls::id); recompui::config::open(); }
            else {
                std::string why;
                if (!restart(false, why)) N.error = "The game could not be restarted: " + why + ".";
            }
            break;
        case Screen::host:
            if (!N.lobby) { // the port could not be opened: try again with what is typed, or go back
                if (button == 0) action_host(N.field_text);
                else action_cancel();
            } else if (button == 0) action_start();
            else if (button == 1) action_input_delay();
            else if (button == 2) action_view();
            else action_cancel();
            break;
        case Screen::join:
            if (!N.lobby) { // the address is asked for
                if (button == 0) action_join(N.field_text);
                else action_cancel();
            } else if (button == 0) action_view();
            else action_cancel();
            break;
        case Screen::server:
            if (N.lookup || N.probe) { close_lobby(); N.error.clear(); } // Cancel while the name is looked up or the server asked: back to the field
            else if (button == 0) action_server(N.field_text, 1);
            else if (button == 1) action_server(N.field_text, 2);
            else if (button == 2) action_server(N.field_text, 3);
            else action_cancel();
            break;
        case Screen::server_host:
            if (!N.lobby) action_cancel(); // still asking the server: the only button is Cancel
            else if (button == 0) action_start();
            else if (button == 1) action_input_delay();
            else if (button == 2) action_view();
            else action_cancel();
            break;
        case Screen::server_join:
            if (!N.room) { // the room code is asked for
                if (button == 0) action_room_join(N.field_text);
                else action_cancel();
            } else if (button == 0 && N.lobby) action_view();
            else action_cancel();
            break;
        case Screen::closed:
            break;
    }
}

void create_screen() {
    using namespace recompui;
    N.context = create_context();
    N.context.open();
    Element* screen = N.context.create_element<Element>(N.context.get_root_element());
    screen->set_display(Display::Flex);
    screen->set_position(Position::Absolute);
    screen->set_top(0);
    screen->set_right(0);
    screen->set_bottom(0);
    screen->set_left(0);
    screen->set_align_items(AlignItems::Center);
    screen->set_justify_content(JustifyContent::Center);
    screen->set_background_color(theme::color::BGOverlay);
    Element* panel = N.context.create_element<Element>(screen);
    panel->set_display(Display::Flex);
    panel->set_flex_direction(FlexDirection::Column);
    panel->set_gap(14, Unit::Dp);
    panel->set_width(100, Unit::Percent);
    panel->set_max_width(1200, Unit::Dp);
    panel->set_height_auto();
    panel->set_padding(36, Unit::Dp);
    panel->set_border_width(theme::border::width, Unit::Dp);
    panel->set_border_radius(theme::border::radius_lg, Unit::Dp);
    panel->set_border_color(theme::color::WhiteA20);
    panel->set_background_color(theme::color::ModalOverlay);
    N.title = N.context.create_element<Label>(panel, "", LabelStyle::Large);
    // The host's address: a line that says what it is for, the address itself large with its Copy button, the others small.
    N.address_intro = N.context.create_element<Label>(panel, "Tell the other players this address:", LabelStyle::Normal);
    N.address_intro->set_display(Display::None);
    N.address_row = N.context.create_element<Element>(panel);
    N.address_row->set_display(Display::None);
    N.address_row->set_flex_direction(FlexDirection::Row);
    N.address_row->set_align_items(AlignItems::Center);
    N.address_row->set_gap(24, Unit::Dp);
    N.address_label = N.context.create_element<Label>(N.address_row, "", LabelStyle::Large);
    N.copy_button = N.context.create_element<Button>(N.address_row, "Copy address", ButtonStyle::Secondary, ButtonSize::Medium);
    N.copy_button->add_pressed_callback([] {
        std::lock_guard guard(N.ui_lock);
        N.presses.push_back(press_copy);
    });
    N.small_label = N.context.create_element<Label>(panel, "", LabelStyle::Small);
    N.small_label->set_display(Display::None);
    for (auto& line : N.lines) {
        line = N.context.create_element<Label>(panel, "", LabelStyle::Normal);
        line->set_display(Display::None);
    }
    N.field_row = N.context.create_element<Element>(panel);
    N.field_row->set_display(Display::None);
    N.field_row->set_flex_direction(FlexDirection::Row);
    N.field_row->set_align_items(AlignItems::Center);
    N.field_row->set_gap(16, Unit::Dp);
    N.field_label = N.context.create_element<Label>(N.field_row, "", LabelStyle::Normal);
    N.field = N.context.create_element<TextInput>(N.field_row);
    N.field->set_min_width(420, Unit::Dp);
    N.field->add_text_changed_callback([](const std::string& text) {
        std::lock_guard guard(N.ui_lock);
        N.typed = text;
    });
    N.field->add_submit_callback([](const std::string& text) {
        std::lock_guard guard(N.ui_lock);
        N.typed = text;
        N.presses.push_back(press_submit);
    });
    N.error_label = N.context.create_element<Label>(panel, "", LabelStyle::Normal);
    N.error_label->set_color(theme::color::Warning);
    N.error_label->set_display(Display::None);
    Element* row = N.context.create_element<Element>(panel);
    row->set_display(Display::Flex);
    row->set_flex_direction(FlexDirection::Row);
    row->set_gap(16, Unit::Dp);
    row->set_margin_top(12, Unit::Dp);
    row->set_as_navigation_container(NavigationType::Horizontal);
    for (std::size_t index = 0; index < button_count; ++index) {
        N.buttons[index] = N.context.create_element<Button>(row, "", index == 0 ? ButtonStyle::Primary : ButtonStyle::Secondary, ButtonSize::Medium);
        N.buttons[index]->add_pressed_callback([index] {
            std::lock_guard guard(N.ui_lock);
            N.presses.push_back(index);
        });
    }
    N.context.set_autofocus_element(N.buttons[0]);
    N.context.close();
}

std::string member_line(const net::LobbyStatus& status, unsigned k) {
    std::string text = "Player " + std::to_string(k + 1) + ": ";
    if (k >= status.members) return text + "(open)";
    const auto& member = status.member[k];
    if (k == 0) text += status.role == net::LobbyRole::host ? "this game (host)" : "the host, " + net::to_text(member.address);
    else if (k == status.self && status.role == net::LobbyRole::member) text += "this game";
    else text += net::to_text(member.address);
    if (k != 0 && member.ping_ms != 0) text += ", ping " + std::to_string(member.ping_ms) + " ms";
    // A game that is not the host's build: named by its platform when that is another one ("Linux build"), else "different build".
    if (k != 0 && member.build != status.member[0].build) {
        const char* platform = net::lobby_platform_text(member.platform);
        text += member.platform != status.member[0].platform && platform[0] != '\0' ? std::string(", ") + platform + " build" : std::string(", different build");
    }
    if (status.phase == net::LobbyPhase::starting && k != 0) text += member.acknowledged ? ", ready" : ", starting...";
    return text;
}

// Said once on every lobby screen while a player's build is not the host's. Start stays allowed: the START tells every game
// not to compare the builds, and the state hashes the games exchange during play still do their work.
std::string builds_line(const net::LobbyStatus& status) {
    return status.mixed_builds ? "Mixed builds: less tested. If the games ever disagree, the game stops with a 'desync' message." : std::string();
}

// How the players reach each other: directly, or through the host's game. In a direct lobby that is a question between the
// members only (three or four players); in a room of a relay server (`room`) it is one for every pair, the host's too, and
// the other way is through the server.
std::string pairs_line(const net::LobbyStatus& status, bool room = false) {
    std::string text;
    for (unsigned a = room ? 0 : 1; a < status.members; ++a)
        for (unsigned b = a + 1; b < status.members; ++b) {
            const net::LobbyPair& pair = status.pair[a][b];
            std::string one = std::to_string(a + 1) + " and " + std::to_string(b + 1);
            if (pair.path == net::LobbyPath::direct) one += " directly" + (pair.ping_ms != 0 ? " (" + std::to_string(pair.ping_ms) + " ms)" : std::string());
            else if (pair.path == net::LobbyPath::via_host)
                one += (room ? " through the server" : " through the host") + (pair.ping_ms != 0 ? " (about " + std::to_string(pair.ping_ms) + " ms)" : std::string());
            else one += " checking...";
            text += (text.empty() ? "" : ", ") + one;
        }
    return text.empty() ? text : "Between the players: " + text + ".";
}
// A connection that is slower than the input delay can hide, or than the game can follow: said, never refused. Input delay 4
// covers about 246 ms there and back at 30 frames a second; with the rollback window of 8 frames, about 780 ms.
std::string slow_line(const net::LobbyStatus& status) {
    const std::uint32_t covered_ms = net::covered_round_trip_us(4, 33333) / 1000, absorbed_ms = net::covered_round_trip_us(4 + 8, 33333) / 1000;
    const std::string trip = "The slowest connection takes " + std::to_string(status.worst_ping_ms) + " ms there and back: ";
    if (status.worst_ping_ms > absorbed_ms) return trip + "too slow, the game will stop and wait again and again.";
    if (status.worst_ping_ms > covered_ms) return trip + "slow, expect corrections (small jumps) during play.";
    return {};
}

// The two local and shared choices, as the buttons say them. The view is a choice only with 3 or 4 players (begin_session()).
std::string view_text(unsigned members) { return members < 3 ? "" : N.own_view ? "View: my screen only" : "View: split screen"; }
std::string delay_text(const net::LobbyStatus& status) {
    return status.input_delay_auto ? "Auto (" + std::to_string(status.input_delay) + ")" : std::to_string(status.input_delay);
}

Content compose() {
    Content c;
    c.error = N.error;
    // The host is told when a game of another version asked to join (that game's own screen says it too): its player needs
    // this version. It is the line under the screen's text, where errors go; it leaves by itself.
    if (c.error.empty() && N.other_version_shown && N.lobby) {
        if (std::chrono::steady_clock::now() - N.other_version_at < std::chrono::seconds(15)) {
            const auto status = N.lobby->status();
            c.error = "A game of another version tried to join (lobby version " + std::to_string(status.their_version) + ", this game has " +
                      std::to_string(N.room ? net::lobby_room_version : net::lobby_version) + "): that player needs this version of the game.";
        } else {
            N.other_version_shown = false;
        }
    }
    switch (N.screen) {
        case Screen::choose:
            c.title = "Netplay";
            c.lines = {"Play Battle mode with 2 to 4 players over the network, one player per PC.",
                       "One player hosts a game; the others join it with the host's address.",
                       "When nobody's PC can be reached from outside: Through a server (somebody runs the relay server and tells its address).",
                       "Set up your controller or keys under Controls first."};
            c.buttons = {"Host a game", "Join a game", "Through a server", "Controls", "Back"};
            break;
        case Screen::host: {
            c.title = "Netplay: host a game";
            if (!N.lobby) {
                c.lines = {"The port could not be opened. Choose another port, or close the program that uses it."};
                c.field_label = "Port";
                c.buttons = {"Open", "Cancel", "", "", ""};
                break;
            }
            const auto status = N.lobby->status();
            const auto& addresses = known_addresses();
            N.shown_address = addresses.empty() ? std::string() : addresses[0].first + ":" + std::to_string(N.port);
            if (addresses.empty()) {
                c.lines.push_back("No network address was found on this PC.");
            } else {
                c.address = N.shown_address;
                c.copy_button = N.copied && std::chrono::steady_clock::now() - N.copied_at < std::chrono::seconds(2) ? "Copied" : "Copy address";
                std::string others;
                for (std::size_t index = 1; index < addresses.size(); ++index) others += (others.empty() ? "" : ", ") + addresses[index].first;
                c.small_text = addresses[0].second ? "This is the Tailscale address of this PC." : "";
                if (!others.empty()) c.small_text += (c.small_text.empty() ? "" : " ") + ("Other addresses of this PC: " + others);
            }
            c.lines.push_back("Port " + std::to_string(N.port) + " (UDP). Allow the game in the firewall if Windows asks.");
            for (unsigned k = 0; k < net::lobby_max_members; ++k) c.lines.push_back(member_line(status, k));
            if (const std::string line = pairs_line(status); !line.empty()) c.lines.push_back(line);
            if (const std::string line = slow_line(status); !line.empty()) c.lines.push_back(line);
            if (const std::string line = builds_line(status); !line.empty()) c.lines.push_back(line);
            c.lines.push_back(status.phase == net::LobbyPhase::starting ? "Starting..." : status.members < 2 ? "Waiting for players." :
                              "Press Start when everybody is here (" + std::to_string(status.members) + " players).");
            c.buttons = {"Start", "Input delay: " + delay_text(status), view_text(status.members), "Cancel", ""};
            c.enabled = {status.phase == net::LobbyPhase::open && status.members >= 2, status.phase == net::LobbyPhase::open, true, true, true};
            break;
        }
        case Screen::join: {
            c.title = "Netplay: join a game";
            if (!N.lobby) {
                c.lines = {"Type or paste (Ctrl+V) the address the host's game shows, for example 100.64.0.5:7000.",
                           "Then click Connect or press Enter. \":7000\" may be left out."};
                c.field_label = "Host address";
                c.buttons = {"Connect", "Cancel", "", "", ""};
                break;
            }
            const auto status = N.lobby->status();
            if (status.phase == net::LobbyPhase::joining) {
                c.lines = {"Asking " + net::to_text(status.host) + " ... no answer yet (" + std::to_string(status.requests_sent) + " requests).",
                           "Check the address, that the host has opened its lobby, and its firewall. The game may also have started already."};
            } else {
                for (unsigned k = 0; k < net::lobby_max_members; ++k) c.lines.push_back(member_line(status, k));
                if (const std::string line = pairs_line(status); !line.empty()) c.lines.push_back(line);
                if (const std::string line = slow_line(status); !line.empty()) c.lines.push_back(line);
                if (const std::string line = builds_line(status); !line.empty()) c.lines.push_back(line);
                c.lines.push_back("Input delay: " + delay_text(status) + (status.input_delay_auto ? " (the host's game chooses it from the connection)." : " (the host's setting)."));
                c.lines.push_back(status.phase == net::LobbyPhase::started ? "Starting..." : "Waiting for the host to start.");
            }
            c.buttons = {view_text(status.phase == net::LobbyPhase::joining ? 0 : status.members), "Cancel", "", "", ""};
            break;
        }
        case Screen::server: {
            c.title = "Netplay: through a server";
            if (N.lookup || N.probe) {
                c.lines = {(N.lookup ? "Looking up " : "Asking the server at ") + N.server_text + " ..."};
                c.buttons = {"Cancel", "", "", "", ""};
                break;
            }
            c.lines = {"A relay server lets you play when nobody's PC can be reached from outside. Whoever runs it tells you its address.",
                       "Type the server's address: numbers like 203.0.113.5, or a name. \":" + std::to_string(net::room_default_port) + "\" may be left out.",
                       "If the server runs on this PC, type 127.0.0.1."};
            if (!N.package_server.empty()) c.lines.push_back("This game came with a server, " + N.package_server + ": an empty field uses it. Another address may be typed.");
            if (!N.server_checked.empty()) c.lines.push_back(N.server_checked);
            c.field_label = "Server address";
            c.buttons = {"Host a game", "Join a game", "Check the server", "Back", ""};
            break;
        }
        case Screen::server_host: {
            c.title = "Netplay: host a game through a server";
            c.buttons = {"Cancel", "", "", "", ""};
            if (!N.room) break;
            const net::RoomStatus room = N.room->status();
            if (!N.lobby) {
                // Two seconds of requests (8) without an answer: say "does not answer", the words the server's own window
                // and the README use, and go on asking (the owner may be starting the server just now).
                if (room.reason == net::RoomReason::busy) c.lines = {"The server at " + N.server_text + " asks to wait a moment (too many requests from this address). Still asking."};
                else if (room.requests_sent <= 8) c.lines = {"Asking the server at " + N.server_text + " for a room ..."};
                else c.lines = {"The server at " + N.server_text + " does not answer (" + std::to_string(room.requests_sent) + " requests so far; still asking).",
                                "Check the address, and that the server is running and its port is forwarded."};
                break;
            }
            const auto status = N.lobby->status();
            N.shown_address = net::show_room_code(room.code);
            c.address_intro = "Tell the other players this room code:";
            c.address = N.shown_address;
            c.copy_button = N.copied && std::chrono::steady_clock::now() - N.copied_at < std::chrono::seconds(2) ? "Copied" : "Copy code";
            // 127.x.x.x: the server runs on this PC. Its owner must not pass that address on: it means "this PC" on every PC.
            const bool here = (N.server.host >> 24) == 127;
            c.small_text = "Server: " + N.server_text + (room.server_ping_ms != 0 ? " (" + std::to_string(room.server_ping_ms) + " ms there and back)" : std::string()) +
                           (here ? ". The others choose Netplay, Through a server, type the PUBLIC address of your router (not 127.0.0.1), then Join a game and this code."
                                 : ". The others choose Netplay, Through a server, type the server's address, then Join a game and this code.");
            for (unsigned k = 0; k < net::lobby_max_members; ++k) c.lines.push_back(member_line(status, k));
            if (const std::string line = pairs_line(status, true); !line.empty()) c.lines.push_back(line);
            if (const std::string line = slow_line(status); !line.empty()) c.lines.push_back(line);
            if (const std::string line = builds_line(status); !line.empty()) c.lines.push_back(line);
            c.lines.push_back(status.phase == net::LobbyPhase::starting ? "Starting..." : status.members < 2 ? "Waiting for players." :
                              "Press Start when everybody is here (" + std::to_string(status.members) + " players).");
            c.buttons = {"Start", "Input delay: " + delay_text(status), view_text(status.members), "Cancel", ""};
            c.enabled = {status.phase == net::LobbyPhase::open && status.members >= 2, status.phase == net::LobbyPhase::open, true, true, true};
            break;
        }
        case Screen::server_join: {
            c.title = "Netplay: join a game through a server";
            if (!N.room) {
                c.lines = {"Type or paste (Ctrl+V) the room code the host's game shows, for example K7Q2-M9XD.",
                           "Then click Connect or press Enter. Small letters, blanks and the dash do not matter.",
                           "Server: " + N.server_text + "."};
                c.field_label = "Room code";
                c.buttons = {"Connect", "Cancel", "", "", ""};
                break;
            }
            const net::RoomStatus room = N.room->status();
            c.buttons = {"", "Cancel", "", "", ""};
            if (!N.lobby) {
                if (room.reason == net::RoomReason::busy) c.lines = {"The server at " + N.server_text + " asks to wait a moment (too many requests from this address). Still asking."};
                else if (room.requests_sent <= 8) c.lines = {"Asking the server at " + N.server_text + " ..."};
                else c.lines = {"The server at " + N.server_text + " does not answer (" + std::to_string(room.requests_sent) + " requests so far; still asking).",
                                "Check the address, and that the server is running and its port is forwarded."};
                break;
            }
            const auto status = N.lobby->status();
            if (status.phase == net::LobbyPhase::joining) {
                c.lines = {"In room " + net::show_room_code(room.code) + ". Asking the host's game ... (" + std::to_string(status.requests_sent) + " requests)."};
                break;
            }
            c.lines.push_back("Room " + net::show_room_code(room.code) + " on " + N.server_text +
                              (room.server_ping_ms != 0 ? " (" + std::to_string(room.server_ping_ms) + " ms there and back)." : "."));
            for (unsigned k = 0; k < net::lobby_max_members; ++k) c.lines.push_back(member_line(status, k));
            if (const std::string line = pairs_line(status, true); !line.empty()) c.lines.push_back(line);
            if (const std::string line = slow_line(status); !line.empty()) c.lines.push_back(line);
            if (const std::string line = builds_line(status); !line.empty()) c.lines.push_back(line);
            c.lines.push_back("Input delay: " + delay_text(status) + (status.input_delay_auto ? " (the host's game chooses it from the connection)." : " (the host's setting)."));
            c.lines.push_back(status.phase == net::LobbyPhase::started ? "Starting..." : "Waiting for the host to start.");
            c.buttons = {view_text(status.members), "Cancel", "", "", ""};
            break;
        }
        case Screen::closed:
            break;
    }
    return c;
}

void draw(const Content& c) {
    using namespace recompui;
    N.context.open();
    N.title->set_text(c.title);
    const bool with_address = !c.address.empty();
    N.address_intro->set_display(with_address ? Display::Block : Display::None);
    N.address_row->set_display(with_address ? Display::Flex : Display::None);
    if (with_address) {
        N.address_intro->set_text(c.address_intro.empty() ? "Tell the other players this address:" : c.address_intro);
        N.address_label->set_text(c.address);
        N.copy_button->set_text(c.copy_button);
    }
    N.small_label->set_display(c.small_text.empty() ? Display::None : Display::Block);
    if (!c.small_text.empty()) N.small_label->set_text(c.small_text);
    for (std::size_t index = 0; index < max_lines; ++index) {
        const bool used = index < c.lines.size();
        N.lines[index]->set_display(used ? Display::Block : Display::None);
        if (used) N.lines[index]->set_text(c.lines[index]);
    }
    N.field_row->set_display(c.field_label.empty() ? Display::None : Display::Flex);
    if (!c.field_label.empty()) {
        N.field_label->set_text(c.field_label);
        if (N.field_screen != N.screen) { // entering the screen: what was used last
            N.field_text = N.screen == Screen::host ? std::to_string(N.port) : N.screen == Screen::server ? offered_server(N.last_server, N.package_server) : N.screen == Screen::server_join ? N.last_code : N.last_host;
            {
                std::lock_guard guard(N.ui_lock);
                N.typed = N.field_text;
            }
            N.field->set_text(N.field_text);
            N.field_screen = N.screen;
        }
    } else {
        N.field_screen = Screen::closed;
    }
    N.error_label->set_display(c.error.empty() ? Display::None : Display::Block);
    if (!c.error.empty()) N.error_label->set_text(c.error);
    Element* first = nullptr; // the control a key press should reach first on a new screen: the text field, else the first button
    for (std::size_t index = 0; index < button_count; ++index) {
        N.buttons[index]->set_display(c.buttons[index].empty() ? Display::None : Display::Flex);
        if (!c.buttons[index].empty()) N.buttons[index]->set_text(c.buttons[index]);
        N.buttons[index]->set_enabled(c.enabled[index]);
        if (first == nullptr && !c.buttons[index].empty() && c.enabled[index]) first = N.buttons[index];
    }
    if (!c.field_label.empty()) first = N.field;
    if (N.focused_screen != N.screen) {
        N.focused_screen = N.screen;
        if (first != nullptr) first->focus();
    }
    N.context.close();
}

// The way through a relay server: the lookup of its name, then the room. When this game is in the room its lobby begins, as
// the host's or as a member's, over the room's link; from then on follow_lobby() goes on as with a direct lobby.
void follow_room() {
    if (N.lookup) {
        bool done = false, ok = false;
        net::Address address;
        std::string why;
        {
            std::lock_guard guard(N.lookup->lock);
            done = N.lookup->done;
            ok = N.lookup->ok;
            address = N.lookup->address;
            why = N.lookup->error;
        }
        if (!done) return;
        const int then = N.lookup_then;
        N.lookup.reset();
        N.lookup_then = 0;
        N.dirty = true;
        if (!ok) { N.error = capital(why) + "."; return; }
        N.server = address;
        if (then == 1) action_room_host();
        else if (then == 3) action_server_check();
        else { N.error.clear(); N.screen = Screen::server_join; }
        return;
    }
    if (N.probe) {
        N.probe->poll();
        const net::RoomProbeStatus found = N.probe->status();
        if (found.result == net::RoomProbeResult::asking) return;
        const std::string port = std::to_string(N.server.port);
        close_lobby(); // the probe and its socket; the screen is the server's, with the address as it was typed
        if (found.result == net::RoomProbeResult::reached)
            N.server_checked = "Checked: the server at " + N.server_text + " answered on UDP port " + port + " (" + std::to_string(found.ping_ms) + " ms). You can host or join a game.";
        else if (found.result == net::RoomProbeResult::other_version)
            N.error = "A relay server answered at " + N.server_text + ", but it is another version (room version " + std::to_string(found.server_version) + ", this game has " +
                      std::to_string(net::room_version) + ").";
        else
            N.error = "No relay server answered at " + N.server_text + " on UDP port " + port + ". Check the address; the server may be off, or a firewall blocks UDP.";
        N.dirty = true;
        return;
    }
    if (!N.room) return;
    N.room->poll();
    const net::RoomStatus status = N.room->status();
    if (status.phase == net::RoomPhase::closed) {
        N.error = room_error(status);
        // A code the server did not take (no such room, full, started): back to the code, to correct it or try another;
        // everything else is about the server or the room itself: back to the server's address.
        const bool about_the_code = !N.room_host && !N.lobby &&
                                    (status.reason == net::RoomReason::no_room || status.reason == net::RoomReason::full || status.reason == net::RoomReason::started);
        close_lobby();
        N.screen = about_the_code ? Screen::server_join : Screen::server;
        N.dirty = true;
        return;
    }
    if (status.phase == net::RoomPhase::inside && !N.room_host) N.last_code.clear(); // taken: nothing to correct
    if (status.phase == net::RoomPhase::inside && !N.lobby) {
        if (!N.room_host && !status.table.present[0]) return; // the table with the host's address is on its way
        N.lobby = std::make_unique<net::Lobby>(lobby_config(true), *N.room, N.clock);
        if (N.room_host) N.lobby->host(delay_setting());
        else N.lobby->join(status.table.address[0]);
        N.dirty = true;
    }
    if (N.lobby) N.lobby->set_relay_leg_ms(status.server_ping_ms);
}

// What happened in the lobby since the last call.
void follow_lobby() {
    if (!N.lobby) return;
    N.lobby->poll();
    const auto status = N.lobby->status();
    if (status.role == net::LobbyRole::host && status.other_versions != N.other_versions_seen) {
        N.other_versions_seen = status.other_versions;
        N.other_version_at = std::chrono::steady_clock::now();
        N.other_version_shown = true;
    }
    if (status.phase == net::LobbyPhase::closed) {
        if (status.reason == net::LobbyReason::start_timeout) N.error = "Player " + std::to_string(status.culprit + 1) + " did not answer the start. The lobby was closed.";
        else if (status.reason == net::LobbyReason::version)
            N.error = "The host's game is another version (lobby version " + std::to_string(status.their_version) + ", this game has " +
                      std::to_string(N.room ? net::lobby_room_version : net::lobby_version) + ").";
        else if (status.reason != net::LobbyReason::left) N.error = capital(net::lobby_reason_text(status.reason)) + ".";
        const bool was_host = status.role == net::LobbyRole::host, through_server = N.room != nullptr;
        if (N.room) N.room->leave();
        close_lobby();
        N.screen = through_server ? Screen::server : was_host ? Screen::choose : Screen::join;
        return;
    }
    if (status.phase != net::LobbyPhase::started) return;
    if (status.role == net::LobbyRole::host) { begin_session(); return; }
    // A member keeps answering the host's repeats of the START for a moment, in case its acknowledgement was lost.
    const auto now = std::chrono::steady_clock::now();
    if (!N.start_seen) { N.start_seen = true; N.started_seen = now; }
    if (now - N.started_seen >= std::chrono::milliseconds(300)) begin_session();
}

void automate() {
    if (N.auto_mode.empty() || N.game_started) return;
    const bool hosting = N.auto_mode == "host" || N.auto_mode == "server-host";
    if (!N.auto_begun) {
        N.auto_begun = true;
        if (N.auto_mode == "host") action_host(environment("SK2_LOBBY_PORT") ? environment("SK2_LOBBY_PORT") : "");
        else if (N.auto_mode == "join") action_join(N.auto_address);
        else action_server(N.auto_server, hosting ? 1 : 2); // the room follows when the server's address is there (follow_room())
        return;
    }
    if (N.auto_mode == "server-join" && !N.auto_joined && N.screen == Screen::server_join && !N.room && N.error.empty()) {
        N.auto_joined = true;
        action_room_join(N.auto_code);
        return;
    }
    // The automatic host starts when its players are there AND the lobby knows how every pair of them talks: a start while a
    // pair is still being checked would send that pair through the host (or the server) whatever its path is, and a test of
    // the paths would show nothing. It then waits until every player's round trip has been measured, and one second more:
    // no person presses Start sooner, and a start in the very instant carries what a game that has only just come up
    // answered while it was still busy with itself (input delay 2 "at least" before the first measurement).
    if (hosting && !N.auto_started && N.lobby && N.lobby->status().phase == net::LobbyPhase::open && N.lobby->status().members >= N.auto_players) {
        const net::LobbyStatus status = N.lobby->status();
        bool decided = true;
        for (unsigned a = N.room ? 0 : 1; a < status.members; ++a)
            for (unsigned b = a + 1; b < status.members; ++b) decided = decided && status.pair[a][b].path != net::LobbyPath::checking;
        for (unsigned k = 1; k < status.members; ++k) decided = decided && status.member[k].ping_ms != 0;
        const auto now = std::chrono::steady_clock::now();
        if (!decided) { N.auto_ready = false; return; }
        if (!N.auto_ready) { N.auto_ready = true; N.auto_ready_since = now; }
        if (now - N.auto_ready_since < std::chrono::seconds(1)) return;
        N.auto_started = true;
        action_start();
    } else if (!N.auto_started) {
        N.auto_ready = false; // a player left again: the second begins anew when they are all there
    }
}

void write_status() {
    static const char* const screens[] = {"closed", "choose", "host", "join", "server", "server_host", "server_join"};
    nlohmann::json json = {{"mode", "netplay"}, {"screen", screens[static_cast<unsigned>(N.screen)]},
                           {"error", N.error}, {"game_started", N.game_started}, {"view", N.own_view ? "own" : "split"}};
    if (N.room) { // through a relay server: the room (its code is what a test reads to let the others join)
        const net::RoomStatus room = N.room->status();
        static const char* const room_phases[] = {"idle", "asking", "inside", "closed"};
        json["room"] = {{"server", net::to_text(N.server)}, {"phase", room_phases[static_cast<unsigned>(room.phase)]}, {"code", room.code}, {"slot", room.slot},
                        {"self", net::to_text(room.self)}, {"locked", room.locked}, {"server_ping_ms", room.server_ping_ms}, {"requests_sent", room.requests_sent},
                        {"forwarded_out", room.forwarded_out}, {"forwarded_in", room.forwarded_in}, {"direct_out", room.direct_out}, {"direct_in", room.direct_in},
                        {"refused", room.refused}, {"early", room.early}};
    }
    if (N.lobby && N.link) {
        const auto status = N.lobby->status();
        static const char* const phases[] = {"idle", "joining", "open", "starting", "started", "closed"};
        const char* const paths[] = {"checking", "direct", N.room ? "via server" : "via host"};
        nlohmann::json roster = nlohmann::json::array(), pairs = nlohmann::json::array();
        for (unsigned k = 0; k < status.members; ++k) roster.push_back({{"address", net::to_text(status.member[k].address)}, {"ping_ms", status.member[k].ping_ms}});
        for (unsigned a = N.room ? 0 : 1; a < status.members; ++a)
            for (unsigned b = a + 1; b < status.members; ++b)
                pairs.push_back({{"a", a}, {"b", b}, {"path", paths[static_cast<unsigned>(status.pair[a][b].path)]}, {"ping_ms", status.pair[a][b].ping_ms}});
        json["lobby"] = {{"role", status.role == net::LobbyRole::host ? "host" : "member"}, {"phase", phases[static_cast<unsigned>(status.phase)]},
                         {"members", status.members}, {"self", status.self}, {"input_delay", status.input_delay},
                         {"input_delay_auto", status.input_delay_auto}, {"port", N.link->local_port()},
                         {"roster", roster}, {"pairs", pairs}, {"worst_ping_ms", status.worst_ping_ms}, {"requests_sent", status.requests_sent}};
        for (unsigned k = 0; k < status.members; ++k) { // the builds as the games reported them (member 0 is the host's)
            char build[20];
            std::snprintf(build, sizeof build, "%016llx", static_cast<unsigned long long>(status.member[k].build));
            json["lobby"]["roster"][k]["build"] = build;
            json["lobby"]["roster"][k]["platform"] = net::lobby_platform_text(status.member[k].platform);
        }
        json["lobby"]["mixed_builds"] = status.mixed_builds;
        if (status.phase == net::LobbyPhase::started) {
            json["lobby"]["routes"] = net::to_text(N.lobby->start_message().routes, N.lobby->start_message().members);
            json["lobby"]["any_build"] = N.lobby->start_message().any_build;
        }
    }
    const std::string text = json.dump();
    if (text == N.status_written) return;
    N.status_written = text;
    const auto path = N.run / "netplay-status.json", temporary = N.run / "netplay-status.json.tmp";
    {
        std::ofstream out(temporary, std::ios::trunc);
        out << text << '\n';
    }
    std::error_code ignored;
    std::filesystem::rename(temporary, path, ignored);
}

std::filesystem::path executable_path() {
#ifdef _WIN32
    wchar_t buffer[32768];
    const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    return length != 0 && length < std::size(buffer) ? std::filesystem::path(buffer, buffer + length) : std::filesystem::path();
#else
    std::error_code error;
    const auto path = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error) return path;
    return N.arguments.empty() ? std::filesystem::path() : std::filesystem::path(N.arguments[0]);
#endif
}

} // namespace

bool active() noexcept { return N.netplay; }
void launcher_shown() noexcept { N.launcher_up.store(true, std::memory_order_release); }
void set_rom_ready(bool ready) noexcept { N.rom_ready.store(ready, std::memory_order_release); }
const std::filesystem::path& run_folder() noexcept { return N.run; }
void set_game(const std::u8string& game_id, const std::string& mod_game_id) {
    N.game_id = game_id;
    N.mod_game_id = mod_game_id;
}

bool prepare_process(int argc, char** argv, std::string& error) {
    for (int index = 0; index < argc; ++index) N.arguments.emplace_back(argv[index]);
    bool asked = false;
    for (int index = 1; index < argc; ++index) asked = asked || std::strcmp(argv[index], "--netplay") == 0;
    if (const char* value = environment("SK2_NETPLAY")) {
        if (std::strcmp(value, "1") != 0) { error = "SK2_NETPLAY must be 1 when set"; return false; }
        asked = true;
    }
    for (const char* name : {"SK2_LOBBY_AUTO", "SK2_LOBBY_PORT", "SK2_LOBBY_TAPE", "SK2_LOBBY_PROLOGUE", "SK2_NETPLAY_RUN_FOLDER"})
        if (!asked && environment(name) != nullptr) { error = std::string(name) + " needs netplay mode (--netplay or SK2_NETPLAY=1)"; return false; }
    if (!asked) return true;
    // The game of a netplay run is started from the Netplay screen, with the session the lobby agreed on: never by `--game`.
    for (int index = 1; index < argc; ++index)
        if (std::strcmp(argv[index], "--game") == 0) { error = "--game cannot be combined with netplay mode: the game is started from the Netplay screen"; return false; }
    // Test hook: the lobby's probes and the session's datagrams of this program do not reach the roster members listed, as if
    // there were no network path to them (the lobby then finds that out and the host carries those pairs).
    if (const char* block = environment("SK2_NET_TEST_BLOCK")) {
        if (!net::parse_endpoints(block, N.test_block)) { error = "SK2_NET_TEST_BLOCK must list roster members like 2 or 1,3"; return false; }
    }
    // Test hook: this program tells the lobby that it is another build, of the named platform, so that one program file can
    // show what a lobby of different builds does (the roster, the START that takes any build). The session is not told.
    if (const char* platform = environment("SK2_LOBBY_TEST_PLATFORM")) {
        const std::string word = platform;
        N.test_platform = word == "windows" ? net::lobby_platform_windows : word == "linux" ? net::lobby_platform_linux : word == "macos" ? net::lobby_platform_macos : net::lobby_platform_unknown;
        if (N.test_platform == net::lobby_platform_unknown) { error = "SK2_LOBBY_TEST_PLATFORM must be windows, linux or macos"; return false; }
    }
    N.netplay = true;
    // SK2_VIEW given: it is this run's choice of view (sk2::view::start() checks its spelling); otherwise netplay.json's, else own.
    if (const char* view = environment("SK2_VIEW")) {
        N.view_from_environment = true;
        N.own_view = std::strcmp(view, "own") == 0;
    }

    if (const char* mode = environment("SK2_LOBBY_AUTO")) {
        const std::string text = mode;
        if (text.rfind("host:", 0) == 0 && text.size() == 6 && text[5] >= '2' && text[5] <= '4') {
            N.auto_mode = "host";
            N.auto_players = static_cast<unsigned>(text[5] - '0');
        } else if (text.rfind("join:", 0) == 0 && text.size() > 5) {
            N.auto_mode = "join";
            N.auto_address = text.substr(5);
        } else if (text.rfind("server-host:", 0) == 0 && text.size() > 14 && text[12] >= '2' && text[12] <= '4' && text[13] == '@') {
            N.auto_mode = "server-host"; // through a relay server: a room for that many players
            N.auto_players = static_cast<unsigned>(text[12] - '0');
            N.auto_server = text.substr(14);
        } else if (const auto at = text.find('@', 12); text.rfind("server-join:", 0) == 0 && at != std::string::npos && at > 12 && at + 1 < text.size()) {
            N.auto_mode = "server-join";
            N.auto_code = text.substr(12, at - 12);
            N.auto_server = text.substr(at + 1);
        } else {
            error = "SK2_LOBBY_AUTO must be host:2, host:3, host:4, join:<address>, server-host:<2..4>@<server> or server-join:<code>@<server>";
            return false;
        }
    }
    if (const char* tape = environment("SK2_LOBBY_TAPE")) {
        N.test_tape = std::filesystem::path(reinterpret_cast<const char8_t*>(tape));
        if (!std::filesystem::is_regular_file(N.test_tape)) { error = "SK2_LOBBY_TAPE does not exist: " + N.test_tape.string(); return false; }
    }
    if (const char* route = environment("SK2_LOBBY_PROLOGUE")) {
        N.prologue_route = route;
        if (N.prologue_route != "battle" && N.prologue_route != "battle+") { error = "SK2_LOBBY_PROLOGUE must be battle or battle+"; return false; }
    }

    // The run folder: every file of this run, so that a player can send it.
    std::error_code failure;
    if (const char* folder = environment("SK2_NETPLAY_RUN_FOLDER")) {
        N.run = std::filesystem::absolute(std::filesystem::path(reinterpret_cast<const char8_t*>(folder)));
    } else {
        const std::time_t now = std::time(nullptr);
        std::tm parts{};
#ifdef _WIN32
        localtime_s(&parts, &now);
#else
        localtime_r(&now, &parts);
#endif
        char stamp[32];
        std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &parts);
        const auto root = std::filesystem::absolute(recompui::file::get_app_folder_path()) / "netplay-runs";
        N.run = root / (std::string("run-") + stamp);
        for (unsigned again = 2; std::filesystem::exists(N.run, failure) && again < 100; ++again) N.run = root / (std::string("run-") + stamp + "-" + std::to_string(again));
    }
    std::filesystem::create_directories(N.run, failure);
    if (failure || !std::filesystem::is_directory(N.run)) { error = "the netplay run folder cannot be created: " + N.run.string(); return false; }
    if (std::filesystem::exists(N.run / "status.json") || std::filesystem::exists(N.run / "session.tape")) {
        error = "the netplay run folder is not fresh: " + N.run.string();
        return false;
    }

    // What a session needs from the start of the program, exactly as a command line would give it.
    default_environment("SK2_FRAME_STEP", "1");
    default_environment("SK2_FRAME_STEP_CONTROL", (N.run / "control.json").string());
    default_environment("SK2_FRAME_STEP_STATUS", (N.run / "status.json").string());
    default_environment("SK2_CHECKPOINT", "1");
    // Lean checkpoints (no trace hashes), unless a test asked for the trace, which excludes them.
    if (environment("SK2_CHECKPOINT_TRACE") == nullptr) default_environment("SK2_CHECKPOINT_LEAN", "1");
    default_environment("SK2_ROLLBACK_SESSION", "1");
    default_environment("SK2_ROLLBACK_SOURCE", "lobby");
    default_environment("SK2_SESSION_ASPECT", "16:9");
    default_environment("SK2_SESSION_HUD_ASPECT", "clamp16x9");
    default_environment("SK2_SESSION_2P_SPLIT", "vertical");
    default_environment("SK2_SAVE_MEMORY", "1");
    // Over a network a gap of more than 100 ms between two frames is common, and each one ran the 60 ms sound queue of a local
    // session dry: a lobby's session keeps 120 ms (include/sk2_audio_reserve.hpp reads this; a value that is set stays).
    default_environment("SK2_ROLLBACK_AUDIO_TARGET_MS", "120");
    return true;
}

void open_from_launcher() { N.launcher_request.store(1, std::memory_order_release); }
void single_player_from_launcher() { N.launcher_request.store(2, std::memory_order_release); }

void update() {
    // What the launcher's entries asked for: a restart into the other mode, or (netplay mode) the Netplay screen again.
    if (const int request = N.launcher_request.exchange(0, std::memory_order_acq_rel)) {
        if (request == 2 || !N.netplay) {
            std::string why;
            if (!restart(request != 2, why)) recompui::message_box(((request == 2 ? "The game could not be restarted: " : "Netplay could not be started: ") + why).c_str());
            return;
        }
        if (!N.game_started && N.screen == Screen::closed) N.screen = Screen::choose;
    }
    if (!N.netplay) return;
    if (N.game_started) {
        // The "Starting the game" panel goes when the session has left the prologue (the session's own notices follow), and in any
        // case after half a minute: it must never stay over a running game.
        const auto now = std::chrono::steady_clock::now();
        if (N.starting_shown && now - N.starting_checked >= std::chrono::milliseconds(50)) {
            N.starting_checked = now;
            const std::string state = sk2::rollback::status().state;
            if ((state != "off" && state != "boot" && state != "prologue") || now - N.starting_since > std::chrono::seconds(30)) {
                recompui::hide_context(N.context);
                N.shown = false;
                N.starting_shown = false;
            }
        }
        return;
    }
    if (ultramodern::is_game_started() || !N.launcher_up.load(std::memory_order_acquire)) return;
    if (!N.opened_once) { // the launcher is up: the Netplay screen opens by itself in this mode
        // ... when a ROM is stored. Without one the launcher stays in front: its first entry is "Select ROM", and the moment
        // a ROM has been accepted there this screen opens. (The status file says why nothing happens, for an unattended start.)
        if (!rom_ready()) {
            if (N.error != no_rom_text) {
                N.error = no_rom_text;
                write_status();
            }
            return;
        }
        N.error.clear();
        N.opened_once = true;
        load_settings();
        if (!sk2::rollback::awaiting_configuration()) {
            N.error = "Netplay is not available: this program was started with a session of its own (SK2_ROLLBACK_SOURCE).";
        }
        N.screen = Screen::choose;
    }
    {
        std::vector<std::size_t> presses;
        {
            std::lock_guard guard(N.ui_lock);
            presses.swap(N.presses);
            N.field_text = N.typed;
        }
        for (const std::size_t button : presses) {
            press(button);
            N.dirty = true;
            if (N.game_started) break;
        }
    }
    follow_room();
    follow_lobby();
    if (N.game_started) { write_status(); return; }
    automate();
    // The screen and the status file follow at 20 Hz, and at once after a button (the addresses of this PC are read for it).
    const auto now = std::chrono::steady_clock::now();
    if (!N.dirty && now - N.composed_at < std::chrono::milliseconds(50)) return;
    N.dirty = false;
    N.composed_at = now;
    const bool show = N.screen != Screen::closed;
    if (show && N.context == recompui::ContextId::null()) create_screen();
    if (show) {
        Content content = compose();
        if (!(content == N.drawn)) {
            draw(content);
            N.drawn = std::move(content);
        }
    }
    if (show != N.shown) {
        if (show) recompui::show_context(N.context, "");
        else recompui::hide_context(N.context);
        N.shown = show;
    }
    write_status();
}

void restore_window(SDL_Window* target) {
    const char* text = environment("SK2_WINDOW_RESTORE");
    if (text == nullptr || target == nullptr) return;
    int x = 0, y = 0, w = 0, h = 0, maximized = 0;
    if (std::sscanf(text, "%d,%d,%d,%d,%d", &x, &y, &w, &h, &maximized) != 5 || w < 64 || h < 64 || w > 16384 || h > 16384) return;
    SDL_SetWindowSize(target, w, h);
    SDL_SetWindowPosition(target, x, y);
    if (maximized != 0) SDL_MaximizeWindow(target);
    unset_environment("SK2_WINDOW_RESTORE"); // for this start only
}

void wait_for_parent(int argc, char** argv) {
#ifdef _WIN32
    for (int index = 1; index + 1 < argc; ++index) {
        if (std::strcmp(argv[index], "--wait-pid") != 0) continue;
        const DWORD pid = static_cast<DWORD>(std::strtoul(argv[index + 1], nullptr, 10));
        if (HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
            WaitForSingleObject(process, 10000);
            CloseHandle(process);
        }
        return;
    }
#else
    (void)argc;
    (void)argv; // the program replaces itself (execv): there is no parent to wait for
#endif
}

bool restart(bool netplay, std::string& error) {
    const std::filesystem::path executable = executable_path();
    if (executable.empty() || !std::filesystem::exists(executable)) { error = "the program file was not found"; return false; }
    if (N.lobby) N.lobby->leave();
    close_lobby(); // the socket must not live on in the new program
    // The window comes back where it is (a windowed one; a fullscreen one comes back fullscreen by its setting).
    if (window != nullptr && (SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) == 0) {
        int x = 0, y = 0, w = 0, h = 0;
        const bool maximized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0;
        SDL_GetWindowPosition(window, &x, &y);
        SDL_GetWindowSize(window, &w, &h);
        set_environment("SK2_WINDOW_RESTORE", std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(w) + "," + std::to_string(h) + "," + (maximized ? "1" : "0"));
    }
    // The new program decides its mode from its command line: what this one set for itself is taken back.
    for (const auto& name : N.set_names) unset_environment(name.c_str());
    unset_environment("SK2_NETPLAY");
    for (const char* name : {"SK2_LOBBY_AUTO", "SK2_LOBBY_PORT", "SK2_LOBBY_TAPE", "SK2_LOBBY_PROLOGUE", "SK2_NETPLAY_RUN_FOLDER"}) unset_environment(name);
    std::vector<std::string> arguments;
    arguments.push_back(executable.string());
    for (std::size_t index = 1; index < N.arguments.size(); ++index) {
        if (N.arguments[index] == "--netplay") continue;
        if (N.arguments[index] == "--wait-pid" || N.arguments[index] == "--game" || N.arguments[index] == "--game-mode") { ++index; continue; }
        arguments.push_back(N.arguments[index]);
    }
    if (netplay) arguments.emplace_back("--netplay");
#ifdef _WIN32
    std::wstring line;
    arguments.emplace_back("--wait-pid");
    arguments.push_back(std::to_string(GetCurrentProcessId()));
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::wstring wide = index == 0 ? executable.wstring() : std::wstring(arguments[index].begin(), arguments[index].end());
        line += (index == 0 ? L"\"" : L" \"") + wide + L"\"";
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process{};
    std::vector<wchar_t> mutable_line(line.begin(), line.end());
    mutable_line.push_back(L'\0');
    if (!CreateProcessW(executable.c_str(), mutable_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
        error = "the program could not be started again (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    ultramodern::quit(); // the new program waits for this one to end, then opens its window
    return true;
#else
    // Nothing this program has open may live on in the new one, except the standard streams.
    if (DIR* directory = opendir("/proc/self/fd")) {
        const int own = dirfd(directory);
        while (const dirent* entry = readdir(directory)) {
            const int descriptor = std::atoi(entry->d_name);
            if (descriptor > 2 && descriptor != own) fcntl(descriptor, F_SETFD, FD_CLOEXEC);
        }
        closedir(directory);
    }
    std::vector<char*> raw;
    for (auto& argument : arguments) raw.push_back(argument.data());
    raw.push_back(nullptr);
    std::fflush(nullptr);
    execv(executable.c_str(), raw.data());
    error = std::string("the program could not be started again (") + std::strerror(errno) + ")";
    return false;
#endif
}

} // namespace sk2::netplay
