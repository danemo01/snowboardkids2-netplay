#pragma once
// Rooms on a relay server: how players meet and play when none of them can be reached from outside.
//
// A relay server (RoomServer, the program sk2-relay-server) is a meeting point and a relay. It is not a player and not an
// endpoint. It keeps rooms: a code, up to four members in fixed slots (slot 0 created the room and is the lobby's host),
// and for each member the address:port its datagrams come from and a token. Members send each other datagrams through it
// in an envelope; the server passes an envelope on to the member it names and reads nothing inside it. The lobby
// (sk2_net_lobby.hpp, room mode) and the session (sk2_net.hpp) run in the games as they do without a server:
//   - RoomLink is the lobby's AddressLink: it makes a room look like a network in which every member is at the address the
//     server sees for it. Lobby datagrams travel through the server, except the lobby's probes (PROBE, PROBE_ACK), which go
//     straight to that address from the same socket: where the routers allow it the pair is found to be direct.
//   - RoomSessionLink is the session's Link (under the Endpoint, like RelayLink for a host relay): a datagram for a peer
//     whose route is "through the server" goes to the server in the envelope, everything else straight to the peer.
//
// Wire, version 1, little-endian. Every datagram between a game and the server begins with the 12-byte header
//   magic "SK2S" (4), version u8, type u8, a u8, b u8, token u32
// (relay_overhead: an enveloped session datagram is no larger than one that travels through a host relay).
//   HELLO     (1) game -> server  a = want (1 create, 2 join), token = the game's nonce (never 0);
//                                 body: code (8 bytes ASCII; zeros to create), zero padding; 64 bytes in all
//   CHALLENGE (2) server -> game  token = that nonce; body: cookie u32; 16 bytes
//   ENTER     (3) game -> server  a = want, token = nonce; body: cookie u32, code (8), zero padding; 64 bytes
//   WELCOME   (4) server -> game  a = your slot, b = flags (bit 0: the room is locked), token = YOUR member token (never 0);
//                                 body: code (8), your address as the server sees it (host u32, port u16),
//                                 table: 4 x { present u8, host u32, port u16 }; 54 bytes
//   KEEP      (5) game -> server  a = slot, b = flags (bit 0: lock the room; from slot 0 only), token = member token;
//                                 body: stamp u32 (the game's clock in ms), zero padding; 44 bytes
//   STATE     (6) server -> game  a = your slot, b = flags (bit 0: locked), token = the receiver's member token;
//                                 body: the stamp echoed u32, table 4 x 7; 44 bytes
//   FWD       (7) game -> server -> game  a = from slot, b = to slot, token = the SENDER's member token on the way in and
//                                 the RECEIVER's on the way out; body: the datagram, 1..max_datagram bytes
//   LEAVE     (8) game -> server  a = slot, token = member token; 12 bytes (sent three times)
//   REFUSE    (9) server -> game  a = reason (RoomReason), b = the server's version, token = the request's token; 12 bytes
// A datagram of another size than its type says, with a field out of range, or with non-zero padding is malformed.
//
// What keeps an open port harmless (the design is in the project notes, "Part S"):
//   - No reply is larger than its request, and nothing is created before a round trip: HELLO is answered by CHALLENGE with
//     a cookie made from a secret of this server run, the sender's address and port, its nonce, what it wants, and the time
//     in 8-second steps; only an ENTER with the cookie of this step or the one before creates a room or a membership.
//   - FWD is passed on only for a member, from that member's address:port (or with its token from a new one: the member
//     has "moved"), to another member of the same room, 13..max_wire bytes: one in, one out, the same size, to the address
//     the server knows, with the token rewritten to the receiver's.
//   - Token buckets per source address and per member; rooms and members are bounded; silent members and idle rooms end.
// Not a security boundary: plain, unauthenticated beyond the tokens, which travel in the clear.
#include "sk2_net.hpp"
#include "sk2_net_relay.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <string>

namespace sk2::net {

constexpr unsigned room_version = 1;
constexpr std::uint16_t room_default_port = 7480;
constexpr unsigned room_slots = 4;          // members of a room (= max_endpoints)
constexpr std::size_t room_code_size = 8;
constexpr std::size_t room_hello_size = 64, room_challenge_size = 16, room_welcome_size = 54, room_keep_size = 44, room_state_size = 44;
inline constexpr char room_code_alphabet[] = "23456789ABCDEFGHJKMNPQRSTVWXYZ"; // 30 characters, none that look alike

enum class RoomReason : std::uint8_t {
    none = 0,
    version = 1,     // the server speaks another room protocol version
    no_room = 2,     // no room has that code (wrong, or the room has ended)
    full = 3,        // the room has four members
    started = 4,     // the room is locked: its game has started
    server_full = 5, // no free room
    busy = 6,        // too many requests from that address: ask again later
    closed = 7,      // the room, or this membership, is gone
    // Local to a game (never on the wire):
    no_answer = 100, // the server did not answer
    lost = 101,      // the server stopped answering while in the room
    left = 102,      // this side left
};
const char* room_reason_text(RoomReason reason) noexcept; // a plain clause, e.g. "there is no room with that code"

// What a player typed or pasted as a room code: blanks, tabs, line ends and '-' do not count, lower case is upper case.
// True: `code` is 8 characters of the alphabet. `shown` (when given): the text tidied up, as far as it goes.
bool parse_room_code(const std::string& text, std::string& code, std::string* shown = nullptr);
std::string show_room_code(const std::string& code); // "K7Q2M9XD" -> "K7Q2-M9XD"

struct RoomTable {
    std::array<bool, room_slots> present{};
    std::array<Address, room_slots> address{}; // as the server sees each member
    bool operator==(const RoomTable&) const = default;
};

// ---- the server -----------------------------------------------------------------------------------------------------------

struct RoomServerConfig {
    unsigned max_rooms = 64;                  // 1..4096
    // Of this run: 128 random bits (all zero is replaced by a fixed non-zero value, for tests). Cookies, room codes and
    // member tokens come from it; a cookie is handed to anybody who asks, so the secret must be too large to search.
    std::array<std::uint32_t, 4> secret{};
    std::string test_code;                    // test hook: the first room gets this code (8 characters of the alphabet)
    std::uint64_t open_silent_us = 10'000'000;   // a member of an open room not heard for this long is removed
    std::uint64_t locked_silent_us = 30'000'000; // the same in a locked room (a starting game is busy for seconds)
    std::uint64_t idle_us = 30'000'000;          // a room through which nothing passed for this long is closed
    unsigned enter_burst = 10;                // HELLO and ENTER per source IP: this many at once, refilled one per second
    unsigned wrong_codes_per_second = 50;     // all sources together; beyond it an ENTER with a wrong code is dropped unanswered
    unsigned forward_per_second = 1000;       // FWD per member (a bucket of that size, refilled at that rate)
    unsigned refusals_per_second = 5;         // REFUSE to a sender that is no member, per source IP
};

struct RoomServerCounters {
    std::uint64_t datagrams = 0;              // received
    std::uint64_t forwarded = 0, forwarded_bytes = 0;
    std::uint64_t refused = 0;                // everything that was not accepted, all causes (the sum of the ones below)
    std::uint64_t foreign = 0;                // not this protocol (magic), or malformed
    std::uint64_t wrong_version = 0;
    std::uint64_t bad_cookie = 0;
    std::uint64_t wrong_code = 0;
    std::uint64_t not_member = 0;             // KEEP or FWD that names no member, a wrong token, or a wrong sender for the slot
    std::uint64_t bad_target = 0;             // FWD to a slot that is empty, the sender's own, or out of range
    std::uint64_t turned_away = 0;            // ENTER with a good cookie that got no room or membership: full, started, server full
    std::uint64_t limited = 0;                // dropped by a rate limit
    std::uint64_t rooms_opened = 0, rooms_closed = 0, members_joined = 0, members_left = 0, members_expired = 0, members_moved = 0;
    std::uint64_t leaves_late = 0;            // LEAVE that names no member: the repeats of one that was obeyed (not part of `refused`)
    std::uint64_t challenges = 0;
    unsigned rooms = 0, members = 0;          // now
};

// One line for the console of the program. `kind`: "room opened", "room closed", "player joined", "player left",
// "player moved". `code` is the room's; `slot` the member's (room events: 0); `text` says the rest in plain words
// (an address, a reason such as "not heard for 10 s").
struct RoomEvent {
    const char* kind = "";
    std::string code;
    unsigned slot = 0;
    std::string text;
};

// The whole server behind an AddressLink and a Clock: no thread, no socket of its own, no file. poll() takes every datagram
// the link has and answers or forwards it at once, then runs the timers. The program around it sleeps on the socket.
class RoomServer {
public:
    RoomServer(const RoomServerConfig& config, AddressLink& link, Clock& clock);
    ~RoomServer();
    RoomServer(const RoomServer&) = delete;
    RoomServer& operator=(const RoomServer&) = delete;

    void poll() noexcept;
    // How long the program may sleep when nothing arrives: until the next timer, in ms (at most 1000).
    unsigned idle_ms() const noexcept;
    RoomServerCounters counters() const noexcept;
    void on_event(std::function<void(const RoomEvent&)> sink);

private:
    struct Impl;
    Impl* impl_;
};

// ---- a game in a room: the lobby's link -----------------------------------------------------------------------------------

enum class RoomPhase : std::uint8_t {
    idle,
    asking,  // HELLO / ENTER sent, no WELCOME yet
    inside,  // a member: table() is valid
    closed,  // over: see `reason`
};

struct RoomLinkConfig {
    Address server;                        // where the server is, as THIS machine reaches it
    std::uint32_t nonce = 0;               // of this program run; random, never 0
    std::uint64_t repeat_us = 250'000;     // HELLO/ENTER while asking; KEEP while inside
    std::uint64_t give_up_us = 0;          // asking: closed with no_answer after this long without any answer (0: never: keeps asking)
    std::uint64_t lost_us = 5'000'000;     // inside: closed with `lost` when the server has not answered for this long
};

struct RoomStatus {
    RoomPhase phase = RoomPhase::idle;
    RoomReason reason = RoomReason::none;
    std::uint8_t server_version = 0;       // reason == version: what the server speaks
    std::string code;                      // inside: the room's code (8 characters)
    unsigned slot = 0;                     // inside: this member's slot
    Address self;                          // inside: this member's address as the server sees it
    RoomTable table;
    bool locked = false;
    std::uint16_t server_ping_ms = 0;      // round trip to the server (the largest of the last 8 KEEP echoes); 0: not measured
    std::uint64_t requests_sent = 0;       // HELLO and ENTER
    std::uint64_t forwarded_out = 0, forwarded_in = 0, direct_out = 0, direct_in = 0;
    std::uint64_t refused = 0;             // datagrams from the server that broke a rule
    std::uint64_t early = 0;               // envelopes from a member newer than the table here: dropped, the table asked for
                                           // at once and the sender repeats (a join seen before the next STATE); not an error
};

class RoomLink final : public AddressLink {
public:
    RoomLink(const RoomLinkConfig& config, AddressLink& inner, Clock& clock) noexcept;
    ~RoomLink() override;
    RoomLink(const RoomLink&) = delete;
    RoomLink& operator=(const RoomLink&) = delete;

    void create() noexcept;                      // idle -> asking: open a room and be its slot 0
    void join(const std::string& code) noexcept; // idle -> asking: enter the room with that code (8 characters of the alphabet)
    void lock() noexcept;                        // slot 0: no more joins; every KEEP says so from now on (and one goes out at once)
    void leave() noexcept;                       // LEAVE three times; closed with `left`
    // Timers only (HELLO/ENTER/KEEP, giving up). The link's owner calls it as often as it polls the lobby. Datagrams from
    // the server are taken in by receive_from(), which the lobby calls; while there is no lobby yet (asking), poll() takes
    // them itself.
    void poll() noexcept;
    RoomStatus status() const noexcept;
    std::uint32_t token() const noexcept;        // inside: this member's token (for RoomSessionLink)

    // The lobby's view. `to` is a member's address of the table: a lobby PROBE or PROBE_ACK (magic "SK2L", type 6 or 7)
    // goes straight there, everything else through the server to that member's slot. False: no such member.
    bool send_to(const Address& to, const std::uint8_t* data, std::size_t size) noexcept override;
    // An envelope from the server arrives as from the address the table has for its sender; a datagram that came straight
    // from somewhere arrives as it is (the lobby accepts a probe only from a member's address). Server messages are
    // handled inside and never returned.
    int receive_from(Address& from, std::uint8_t* buffer, std::size_t capacity) noexcept override;

private:
    struct Impl;
    Impl* impl_;
};

// ---- is a server there? ---------------------------------------------------------------------------------------------------

// Asks a relay server whether it is there, before a room is created or joined: a HELLO, repeated; the server's CHALLENGE
// (or a REFUSE that names this probe's nonce) is the answer. No ENTER follows, so no room is opened and the server keeps
// nothing. Datagrams from any other address, or that do not name the nonce, are ignored.
enum class RoomProbeResult : std::uint8_t {
    asking,
    reached,       // a server of this room protocol version answered
    other_version, // a server answered, and speaks `server_version`
    no_answer,     // nothing came back within give_up_us
};
struct RoomProbeConfig {
    Address server;
    std::uint32_t nonce = 0;             // random, never 0
    std::uint64_t repeat_us = 250'000;
    std::uint64_t give_up_us = 3'000'000;
};
struct RoomProbeStatus {
    RoomProbeResult result = RoomProbeResult::asking;
    std::uint8_t server_version = 0;     // other_version only
    std::uint16_t ping_ms = 0;           // reached: from the last HELLO to the answer (1 at least)
};
class RoomProbe {
public:
    // The first HELLO goes out here. `inner` and `clock` must outlive the probe.
    RoomProbe(const RoomProbeConfig& config, AddressLink& inner, Clock& clock) noexcept;
    void poll() noexcept; // takes what has arrived, repeats the HELLO, gives up
    RoomProbeStatus status() const noexcept { return status_; }

private:
    void send(std::uint64_t now) noexcept;
    RoomProbeConfig config_;
    AddressLink& inner_;
    Clock& clock_;
    RoomProbeStatus status_;
    std::uint64_t began_us_ = 0, sent_us_ = 0;
};

// ---- a game in a room: the session's link ---------------------------------------------------------------------------------

struct RoomSessionCounters {
    std::uint64_t wrapped = 0;       // datagrams sent to the server in an envelope
    std::uint64_t unwrapped = 0;     // envelopes accepted
    std::uint64_t refused = 0;       // from the server, breaking a rule (version, token, slots, a pair that is not relayed, content)
    std::uint64_t stray_direct = 0;  // plain datagrams from a peer whose route is the server
    std::uint64_t blocked = 0;       // test block: plain datagrams not sent, or not taken
    std::uint64_t server_closed = 0; // REFUSE "closed" from the server: the room is gone (it was restarted, or dropped this member)
    std::uint64_t lobby_late = 0;    // left over from the lobby and dropped: the server's last STATE, a member's repeated lobby datagram
};

// Under the Endpoint. `inner` addresses the endpoints by index and the server at relay_peer (UdpLink::set_peer).
// `slot[k]` is the room slot of endpoint k; `routes` says which pairs talk through the server (any pair, endpoint 0 too).
// A relayed peer: send() wraps (FWD, a = slot[self], b = slot[peer], this member's token) and sends to relay_peer; an
// envelope is taken only from relay_peer, with this member's token, for this slot, from the slot of an endpoint whose pair
// with this one is relayed, beginning with the session protocol's magic ("SK2N"). A direct peer: as it is.
// `block`: test hook as in RelayLink (bit k: no plain datagram to or from endpoint k). One thread.
class RoomSessionLink final : public Link {
public:
    RoomSessionLink(Link& inner, unsigned endpoints, unsigned self, const Routes& routes, const std::array<std::uint8_t, max_endpoints>& slot,
                    std::uint32_t token, std::uint8_t block = 0);
    bool send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept override;
    int receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept override;
    RoomSessionCounters counters() const noexcept { return counters_; }

private:
    Link& inner_;
    const unsigned endpoints_, self_;
    const Routes routes_;
    const std::array<std::uint8_t, max_endpoints> slot_;
    const std::uint32_t token_;
    const std::uint8_t block_;
    RoomSessionCounters counters_;
};

} // namespace sk2::net
