#pragma once

// The netplay lobby: how 2 to 4 game programs find each other before a session exists. One player HOSTS, the others JOIN
// by the host's address alone; the host decides who is which endpoint and tells every member the whole roster with each
// member's address as the host sees it; when the host starts, every member receives the complete session configuration
// (LobbyStart) and configures the same session from it. Then the lobby is over and the session transport (sk2_net.hpp,
// Endpoint) takes the same socket.
//
// Like the transport, the lobby is a state machine driven by poll(): no thread, no blocking call, no clock but the injected
// one. It speaks through an AddressLink (sk2_net.hpp: datagrams to and from addresses, because the host does not know who
// will join); UdpLink implements it beside the transport's index-addressed Link.
//
// Wire (src/net/lobby.cpp): magic "SK2L", version, type, body, CRC-32. Lobby and session datagrams cannot be mistaken for
// each other. Every length and count is checked; nothing depends on a single datagram: JOIN and ROSTER are repeated every
// 250 ms and are each other's keep-alive, START is repeated until it is acknowledged, LEAVE is sent three times.
//
// Addresses and paths. A member reaches the host at the address its player typed, and every other member at the address
// the HOST observed for it. Whether two members can really talk at those addresses is found out here: every member probes
// every other member (PROBE, answered by PROBE_ACK: an answer that comes back shows both directions of that pair), tells
// the host what it found with every JOIN, and the host's START says for every pair of members whether they talk directly
// or THROUGH THE HOST (sk2_net_relay.hpp), which every member reached in order to join. So a player needs a network path to
// the host only: one LAN, Tailscale, a VPN, or a forwarded port of the host. A pair is direct only when both members say
// so; a pair that is still being checked when the host starts goes through the host, which always works.
//
// Version 2: JOIN carries the member's findings, ROSTER the table of pairs, START the routes; PROBE and PROBE_ACK are new.
// Version 3 (4 in a room of a relay server): the BUILDS. Every member says with its JOIN which build it is (a digest of what
// the session's identity compares as "the executable", and its platform), the ROSTER shows every member's, and when a
// member's build differs from the host's the START says "any build" for all: the session then does not compare the
// executable, and nobody has to set anything. With equal builds the START says nothing of the kind and the session compares
// the executable as strictly as before. The lobby believes what a member says; a member that says the host's build and is
// another one is caught by the session's own identity exchange, which compares what each program really is. A JOIN also
// says whether its program runs with the developer's override (SK2_INPUT_ALLOW_BUILD_DIFFERENCE): one such program makes
// the START say "any build" as well, so that the override no longer has to be set on every machine.
// Not a security boundary: plain and unauthenticated, like the transport.

#include "sk2_net.hpp"
#include "sk2_net_relay.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace sk2::net {

constexpr unsigned lobby_version = 3;
constexpr unsigned lobby_room_version = 4; // what a lobby in a room of a relay server speaks (LobbyConfig::room)
constexpr unsigned lobby_max_members = 4;
constexpr std::size_t lobby_max_text = 15; // bytes of a short text field on the wire

// The platform word of a build, as a member reports it. Shown for a member whose build is not the host's ("Linux build").
constexpr std::uint8_t lobby_platform_unknown = 0, lobby_platform_windows = 1, lobby_platform_linux = 2, lobby_platform_macos = 3;
constexpr std::uint8_t lobby_platform_here =
#if defined(_WIN32)
    lobby_platform_windows;
#elif defined(__APPLE__)
    lobby_platform_macos;
#elif defined(__linux__)
    lobby_platform_linux;
#else
    lobby_platform_unknown;
#endif
const char* lobby_platform_text(std::uint8_t platform) noexcept; // "Windows", "Linux", "macOS"; "" when unknown
// The build number a member reports: a 64-bit digest (FNV-1a) of the text the session's identity compares for the
// executable, so that two programs report the same number exactly when a strict session would accept each other's build.
std::uint64_t lobby_build_of(const std::string& executable_item) noexcept;
constexpr std::uint8_t lobby_delay_auto = 0xFF; // host(), set_input_delay(): the host's lobby chooses the delay from the round trips

std::string to_text(const Address& address); // "a.b.c.d:port"
// "a.b.c.d" (then `default_port`) or "a.b.c.d:port"; decimal octets, a port of 1..65535, nothing else. False otherwise.
bool parse_address_text(const std::string& text, std::uint16_t default_port, Address& out) noexcept;
// What a player typed or pasted: the same after blanks, tabs and line ends around it are dropped. `trimmed` (when given)
// receives the text without them, parsed or not.
bool parse_typed_address(const std::string& text, std::uint16_t default_port, Address& out, std::string* trimmed = nullptr);

// 100.64.0.0/10, the range Tailscale gives its machines (host byte order).
constexpr bool is_tailscale(std::uint32_t host) noexcept { return (host & 0xFFC00000u) == ((100u << 24) | (64u << 16)); }
// The order in which a host shows its own IPv4 addresses (host byte order), the first being the one to tell the other
// players: Tailscale's first, then `route` (the address of the adapter the default route leaves by; 0: unknown), then the
// others, each group ascending. Duplicates are dropped, and loopback addresses unless they are all there is.
std::vector<std::uint32_t> lobby_address_order(std::vector<std::uint32_t> found, std::uint32_t route);

// The session every member configures. Equal on every member except `address[0]`: the host's own entry is the address a
// joiner reached it at (filled in by that joiner); the host leaves it empty.
struct LobbyStart {
    std::uint32_t nonce = 0;                               // of this session (never 0 on the wire)
    std::uint8_t members = 0;                              // 2..4: the endpoints, member k is endpoint k
    std::array<Address, lobby_max_members> address{};      // by endpoint
    std::array<std::int8_t, port_count> port_owner{no_owner, no_owner, no_owner, no_owner};
    std::uint8_t input_delay = 1;
    std::uint32_t period_us = 33333;
    std::uint8_t window = 8;
    std::uint8_t hash_every = 30;
    std::uint16_t timeout_ms = 10000;
    std::uint16_t connect_timeout_ms = 30000;
    std::string pin_aspect = "16:9", pin_hud = "clamp16x9", pin_split = "vertical"; // the three session pins, as their setting texts
    std::string prologue;                                  // "battle+:N" or "battle:N" (sk2_prologue.hpp)
    Routes routes;                                         // the pairs of members that talk through the host
    std::uint8_t save_mode = 0;                            // 0: the zero save, in memory
    // The session does not compare the executable. start() decides it: a member's build is not the host's, or a program of
    // the lobby runs with the developer's override. Every member applies it from here; otherwise it is false and the session
    // compares the executable as always.
    bool any_build = false;
    bool operator==(const LobbyStart&) const = default;
};

enum class LobbyRole : std::uint8_t { none, host, member };
enum class LobbyPhase : std::uint8_t {
    idle,     // nothing asked yet
    joining,  // member: asking the host, no roster yet
    open,     // the roster is known and may still change
    starting, // host: START is out, not every member has acknowledged
    started,  // the session configuration is final: start_message() is valid, the caller hands the socket to the session
    closed,   // over: see `reason`
};
enum class LobbyReason : std::uint8_t {
    none,
    left,            // this side left
    host_cancelled,  // the host closed the lobby
    kicked_timeout,  // member: the host dropped this member (not heard)
    lost_host,       // member: the host was not heard for too long
    full,            // member: the lobby has 4 members
    already_started, // member: the host has started
    version,         // the other side speaks another lobby version
    start_timeout,   // host: a member did not acknowledge the start
};
const char* lobby_reason_text(LobbyReason reason) noexcept;

struct LobbyMember {
    std::uint32_t nonce = 0;
    Address address;            // as the host sees it; member 0 (the host) is empty on the host, the joined address on a member
    std::uint16_t ping_ms = 0;  // host <-> member round trip as the host measured it; 0: not yet
    std::uint64_t build = 0;    // as the member reported it (LobbyConfig::build); the host's own in member 0
    std::uint8_t platform = 0;  // lobby_platform_*
    bool acknowledged = false;  // host, while starting: the member has the START
    bool operator==(const LobbyMember&) const = default;
};

// How two programs of a lobby talk to each other.
enum class LobbyPath : std::uint8_t {
    checking, // not known yet (a member: no answer to its probes so far, for less than LobbyConfig::reach_us)
    direct,   // at the addresses of the roster
    via_host, // no direct path (a member: its probes went unanswered for reach_us): the host carries the pair
};
struct LobbyPair {
    LobbyPath path = LobbyPath::checking;
    std::uint16_t ping_ms = 0; // round trip: measured (direct), the sum of the two members' round trips to the host (via host); 0: not known
    bool operator==(const LobbyPair&) const = default;
};

struct LobbyStatus {
    LobbyRole role = LobbyRole::none;
    LobbyPhase phase = LobbyPhase::idle;
    LobbyReason reason = LobbyReason::none;
    unsigned self = 0;                     // this program's place in `member` (0: the host)
    unsigned members = 0;
    std::array<LobbyMember, lobby_max_members> member{};
    std::uint8_t input_delay = 1;          // the delay a start would carry now (the host's choice), as every member shows it
    bool input_delay_auto = false;         // the host left the choice to its lobby (auto_input_delay of the slowest pair's round trip)
    bool mixed_builds = false;             // a member's build is not the host's (a start carries any_build then)
    std::uint16_t revision = 0;            // of the roster
    Address host;                          // member: the address asked
    unsigned culprit = 0;                  // start_timeout: the member that did not answer
    std::uint8_t their_version = 0;        // version: what the other side speaks (host: the last game of another version that asked)
    std::uint64_t other_versions = 0;      // host: datagrams of another lobby version so far (each refused; nothing else happens)
    // pair[a][b], a != b: how members a and b talk, as the host decided it (and every member shows it). With the host
    // (a or b is 0) always direct, with the round trip the host measured.
    std::array<std::array<LobbyPair, lobby_max_members>, lobby_max_members> pair{};
    std::uint16_t worst_ping_ms = 0;       // the round trip of the slowest pair of the lobby that is known; the automatic delay goes by it
    // Member: what its own probes say about each other member (its report to the host).
    std::array<LobbyPair, lobby_max_members> reach{};
    std::uint64_t probes_sent = 0, probes_answered = 0;
    // Counters.
    std::uint64_t requests_sent = 0;       // member: JOINs sent
    std::uint64_t datagrams_received = 0;  // lobby datagrams accepted
    std::uint64_t malformed = 0;           // right magic, wrong content
    std::uint64_t foreign = 0;             // another magic, or from an address that has no business here
};

struct LobbyConfig {
    std::uint32_t nonce = 0;               // of this program run; random, never 0
    std::uint64_t build = 0;               // this program's build (lobby_build_of) and platform, reported with every JOIN
    std::uint8_t platform = lobby_platform_here;
    bool any_build = false;                // the developer's override on this machine (SK2_INPUT_ALLOW_BUILD_DIFFERENCE)
    std::uint64_t repeat_us = 250'000;     // JOIN and ROSTER
    std::uint64_t start_repeat_us = 100'000;
    std::uint64_t silent_us = 5'000'000;   // a member (or the host) not heard for this long is gone
    std::uint64_t start_timeout_us = 5'000'000;
    std::uint32_t period_us = 33333;       // the session's tick, for the automatic input delay
    std::uint64_t reach_us = 2'000'000;    // probes: unanswered for this long means no direct path; an answer counts for this long
    // Test hook: bit k set = this program neither probes roster member k nor answers its probes, as if there were no
    // network path between the two (the session's RelayLink has the same hook for its datagrams).
    std::uint8_t test_block = 0;
    // The lobby runs in a room of a relay server (sk2_net_room.hpp; its link is a RoomLink): nobody is reachable by
    // definition, so EVERY pair is probed, the host's too (the host probes and answers probes, a member reports about up to
    // three others), the roster carries every pair, and a pair that is not direct is carried by the SERVER (LobbyPath::via_host
    // then reads "through the server"; routes may name endpoint 0). The wire is lobby_room_version: a lobby in a room and a
    // direct lobby refuse each other as different versions.
    bool room = false;
};

class Lobby {
public:
    Lobby(const LobbyConfig& config, AddressLink& link, Clock& clock) noexcept;
    ~Lobby();
    Lobby(const Lobby&) = delete;
    Lobby& operator=(const Lobby&) = delete;

    void host(std::uint8_t input_delay) noexcept;      // become the host of an empty lobby
    void join(const Address& host) noexcept;           // ask `host` to be let in
    // Host, while open: 0..8 frames, or lobby_delay_auto (also for host()): the delay is then auto_input_delay() of the
    // round trip of the slowest pair of the lobby (host and member as the host measured it, two members as they reported
    // it or, for a pair without a direct path, the sum of their round trips to the host; each the MEDIAN of its last eight
    // measurements, two seconds, so that a game that stood still for a moment does not set the delay of a session; 2 at
    // least while one is not measured yet), is shown to every member as it changes, and is fixed when the host starts.
    void set_input_delay(std::uint8_t input_delay) noexcept;
    // Room mode, host: its own round trip to the relay server in ms (RoomStatus::server_ping_ms; 0: not measured). The host's
    // round trip to a member covers both legs; a pair of two members through the server is shown and counted as
    // ping(a) + ping(b) - 2 x this: the sum of their two legs, from measured values only.
    void set_relay_leg_ms(std::uint16_t leg_ms) noexcept;
    // Receives, runs the timers, sends what is due. Call it a few times per repeat interval.
    void poll() noexcept;
    // Host, with 2..4 members: freezes the roster and sends `base` (its nonce, members, addresses and port map are filled
    // in here: member k is endpoint k and owns port k). False: not possible now.
    bool start(const LobbyStart& base) noexcept;
    // Host: closes the lobby for everybody. Member: leaves it. Idempotent.
    void leave() noexcept;

    LobbyStatus status() const noexcept;
    const LobbyStart& start_message() const noexcept;  // valid in phase `started`

private:
    struct Impl;
    Impl* impl_;
};

} // namespace sk2::net
