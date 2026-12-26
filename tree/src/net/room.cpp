// Rooms on a relay server, the games' side (include/sk2_net_room.hpp): the wire helpers that the server shares, the texts,
// room codes as a player types them, RoomLink (the lobby's link) and RoomSessionLink (the session's link).
#include "room_wire.hpp"

#include <cstring>
#include <new>

namespace sk2::net {

// ---- wire (room_wire.hpp) ---------------------------------------------------------------------------------------------------
namespace room_wire {

namespace {
constexpr std::uint8_t magic[4] = {'S', 'K', '2', 'S'};
}

std::uint32_t get32(const std::uint8_t* at) noexcept {
    return at[0] | (static_cast<std::uint32_t>(at[1]) << 8) | (static_cast<std::uint32_t>(at[2]) << 16) | (static_cast<std::uint32_t>(at[3]) << 24);
}

void put32(std::uint8_t* at, std::uint32_t value) noexcept {
    for (unsigned byte = 0; byte < 4; ++byte) at[byte] = static_cast<std::uint8_t>(value >> (8 * byte));
}

bool read_header(const std::uint8_t* data, std::size_t size, Header& out) noexcept {
    if (data == nullptr || size < header_size || std::memcmp(data, magic, sizeof magic) != 0) return false;
    out.version = data[4];
    out.type = data[5];
    out.a = data[6];
    out.b = data[7];
    out.token = get32(data + 8);
    return true;
}

void write_header(std::uint8_t* out, std::uint8_t type, std::uint8_t a, std::uint8_t b, std::uint32_t token) noexcept {
    std::memcpy(out, magic, sizeof magic);
    out[4] = static_cast<std::uint8_t>(room_version);
    out[5] = type;
    out[6] = a;
    out[7] = b;
    put32(out + 8, token);
}

bool all_zero(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint8_t any = 0;
    for (std::size_t at = 0; at < size; ++at) any = static_cast<std::uint8_t>(any | data[at]);
    return any == 0;
}

bool valid_code(const std::uint8_t* code) noexcept {
    for (std::size_t at = 0; at < room_code_size; ++at)
        if (code[at] == 0 || std::strchr(room_code_alphabet, static_cast<char>(code[at])) == nullptr) return false;
    return true;
}

void write_address(std::uint8_t* out, const Address& address) noexcept {
    put32(out, address.host);
    out[4] = static_cast<std::uint8_t>(address.port);
    out[5] = static_cast<std::uint8_t>(address.port >> 8);
}

Address read_address(const std::uint8_t* in) noexcept {
    Address address;
    address.host = get32(in);
    address.port = static_cast<std::uint16_t>(in[4] | (in[5] << 8));
    return address;
}

void write_table(std::uint8_t* out, const RoomTable& table) noexcept {
    std::memset(out, 0, table_size);
    for (unsigned slot = 0; slot < room_slots; ++slot) {
        if (!table.present[slot]) continue;
        out[slot * 7] = 1;
        write_address(out + slot * 7 + 1, table.address[slot]);
    }
}

bool read_table(const std::uint8_t* in, RoomTable& table) noexcept {
    RoomTable read;
    for (unsigned slot = 0; slot < room_slots; ++slot) {
        const std::uint8_t* entry = in + slot * 7;
        if (entry[0] > 1) return false;
        if (entry[0] == 0) {
            if (!all_zero(entry + 1, 6)) return false;
            continue;
        }
        read.present[slot] = true;
        read.address[slot] = read_address(entry + 1);
        if (read.address[slot].port == 0) return false;
    }
    table = read;
    return true;
}

} // namespace room_wire

namespace {

using namespace room_wire;

constexpr std::uint8_t session_magic[4] = {'S', 'K', '2', 'N'}; // src/net/protocol.cpp: what a session datagram begins with
constexpr std::uint8_t lobby_magic[4] = {'S', 'K', '2', 'L'};   // src/net/lobby.cpp
constexpr std::uint8_t lobby_probe = 6, lobby_probe_ack = 7;     // the lobby's datagram types that travel straight
constexpr std::uint64_t busy_repeat_us = 1'000'000;              // asking after REFUSE "busy": the server's bucket refills one per second
constexpr unsigned echo_count = 8;

bool is_reason_on_wire(std::uint8_t reason) noexcept { return reason >= static_cast<std::uint8_t>(RoomReason::version) && reason <= static_cast<std::uint8_t>(RoomReason::closed); }

} // namespace

// ---- texts and codes --------------------------------------------------------------------------------------------------------

const char* room_reason_text(RoomReason reason) noexcept {
    switch (reason) {
        case RoomReason::none: return "";
        case RoomReason::version: return "the server is a different version";
        case RoomReason::no_room: return "there is no room with that code";
        case RoomReason::full: return "the room is full (4 players)";
        case RoomReason::started: return "that game has started already";
        case RoomReason::server_full: return "the server has no free room";
        case RoomReason::busy: return "the server asks to wait a moment (too many requests from this address)";
        case RoomReason::closed: return "the room is gone";
        case RoomReason::no_answer: return "the server does not answer";
        case RoomReason::lost: return "the server no longer answers";
        case RoomReason::left: return "left the room";
    }
    return "";
}

bool parse_room_code(const std::string& text, std::string& code, std::string* shown) {
    std::string typed;
    bool known = true;
    for (char c : text) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '-') continue;
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if (c == '\0' || std::strchr(room_code_alphabet, c) == nullptr) known = false;
        typed.push_back(c);
    }
    // What was typed stays visible, a wrong character too: the player sees what to correct.
    if (shown != nullptr) *shown = typed.size() > room_code_size / 2 ? typed.substr(0, room_code_size / 2) + "-" + typed.substr(room_code_size / 2) : typed;
    if (!known || typed.size() != room_code_size) return false;
    code = typed;
    return true;
}

std::string show_room_code(const std::string& code) {
    if (code.size() != room_code_size) return code;
    return code.substr(0, room_code_size / 2) + "-" + code.substr(room_code_size / 2);
}

// ---- RoomLink ---------------------------------------------------------------------------------------------------------------

struct RoomLink::Impl {
    Impl(const RoomLinkConfig& config_, AddressLink& inner_, Clock& clock_) noexcept : config(config_), inner(inner_), clock(clock_) {}

    RoomLinkConfig config;
    AddressLink& inner;
    Clock& clock;

    RoomPhase phase = RoomPhase::idle;
    RoomReason reason = RoomReason::none;
    std::uint8_t server_version = 0;
    std::uint8_t want = 0;
    std::uint8_t code[room_code_size] = {};
    bool have_cookie = false, busy = false;
    std::uint32_t cookie = 0;
    std::uint32_t token = 0; // the member token; 0 until WELCOME
    unsigned slot = 0;
    Address self;
    RoomTable table;
    bool locked = false, lock_wanted = false;
    std::uint64_t next_send_us = 0;   // the next HELLO, ENTER or KEEP
    std::uint64_t last_answer_us = 0; // asking: when the server last said anything (or when asking began); inside: the last STATE
    std::uint16_t echo[echo_count] = {};
    unsigned echoes = 0;
    std::uint64_t requests_sent = 0, forwarded_out = 0, forwarded_in = 0, direct_out = 0, direct_in = 0, refused = 0, early = 0;
    std::uint64_t table_asked_us = 0; // the last KEEP that an early envelope caused

    void close(RoomReason why) noexcept {
        phase = RoomPhase::closed;
        reason = why;
    }

    void start(std::uint8_t what) noexcept {
        if (phase != RoomPhase::idle) return;
        if (config.nonce == 0 || config.server.port == 0) { close(RoomReason::no_answer); return; } // nothing could ever answer
        want = what;
        phase = RoomPhase::asking;
        const std::uint64_t now = clock.now_us();
        last_answer_us = now;
        send_request(now);
    }

    // HELLO while there is no cookie, ENTER with it. Both are 64 bytes: larger than anything the server answers.
    void send_request(std::uint64_t now) noexcept {
        std::uint8_t wire[room_hello_size] = {};
        write_header(wire, have_cookie ? type_enter : type_hello, want, 0, config.nonce);
        if (have_cookie) {
            put32(wire + header_size, cookie);
            std::memcpy(wire + header_size + 4, code, room_code_size);
        } else {
            std::memcpy(wire + header_size, code, room_code_size);
        }
        inner.send_to(config.server, wire, sizeof wire);
        ++requests_sent;
        next_send_us = now + (busy ? busy_repeat_us : config.repeat_us);
    }

    void send_keep(std::uint64_t now) noexcept {
        std::uint8_t wire[room_keep_size] = {};
        write_header(wire, type_keep, static_cast<std::uint8_t>(slot), lock_wanted ? flag_locked : std::uint8_t{0}, token);
        put32(wire + header_size, static_cast<std::uint32_t>(now / 1000));
        inner.send_to(config.server, wire, sizeof wire);
        next_send_us = now + config.repeat_us;
    }

    void timers() noexcept {
        const std::uint64_t now = clock.now_us();
        if (phase == RoomPhase::asking) {
            if (config.give_up_us != 0 && now - last_answer_us >= config.give_up_us) close(RoomReason::no_answer);
            else if (now >= next_send_us) send_request(now);
        } else if (phase == RoomPhase::inside) {
            if (config.lost_us != 0 && now - last_answer_us >= config.lost_us) close(RoomReason::lost);
            else if (now >= next_send_us) send_keep(now);
        }
    }

    void on_refuse(const Header& header, std::uint64_t now) noexcept {
        // The server echoes the token of what it refuses: the nonce of a HELLO or ENTER, the member token of a KEEP or FWD.
        // Anything else was not caused by this game.
        const std::uint32_t expected = phase == RoomPhase::asking ? config.nonce : token;
        if (header.token != expected || !is_reason_on_wire(header.a)) { ++refused; return; }
        const RoomReason why = static_cast<RoomReason>(header.a);
        if (why == RoomReason::version) {
            if (header.b == room_version) { ++refused; return; } // "another version" from a server that speaks this one
            server_version = header.b;
            close(why);
            return;
        }
        if (header.version != room_version) { ++refused; return; }
        if (phase == RoomPhase::asking) {
            last_answer_us = now;
            if (why == RoomReason::busy) { // keep asking, slower: the server's bucket for this address refills one per second
                if (!busy || next_send_us < now + config.repeat_us) next_send_us = now + busy_repeat_us;
                busy = true;
                reason = why;
                return;
            }
            close(why);
            return;
        }
        if (why == RoomReason::closed) close(why);
        else ++refused; // a member is never told "full" or "busy"
    }

    // One datagram that came from the server's address. True: it is an envelope for the lobby, whose sender is `from_slot`
    // and whose content begins at wire + header_size.
    bool on_server(const std::uint8_t* wire, std::size_t size, unsigned& from_slot) noexcept {
        if (phase != RoomPhase::asking && phase != RoomPhase::inside) return false; // nothing is expected
        const std::uint64_t now = clock.now_us();
        Header header;
        if (!read_header(wire, size, header)) { ++refused; return false; }
        if (header.type == type_refuse && size == header_size) { on_refuse(header, now); return false; }
        if (header.version != room_version) { ++refused; return false; }
        switch (header.type) {
            case type_challenge: {
                if (phase != RoomPhase::asking || size != room_challenge_size || header.token != config.nonce || header.a != 0 || header.b != 0) break;
                const bool first = !have_cookie;
                cookie = get32(wire + header_size); // a newer challenge replaces the cookie: the old one may have aged
                have_cookie = true;
                busy = false;
                reason = RoomReason::none;
                last_answer_us = now;
                if (first) send_request(now); // the ENTER at once; its repeats follow by the timer
                return false;
            }
            case type_welcome: {
                RoomTable seen;
                if (size != room_welcome_size || header.a >= room_slots || (header.b & ~flag_locked) != 0 || header.token == 0 ||
                    !valid_code(wire + header_size) || !read_table(wire + header_size + room_code_size + 6, seen))
                    break;
                const Address me = read_address(wire + header_size + room_code_size);
                if (!seen.present[header.a] || !(seen.address[header.a] == me)) break;
                if (phase == RoomPhase::inside) {
                    if (header.token != token) break;
                    return false; // the answer to a repeated ENTER that was still on its way
                }
                if (!have_cookie) break; // no ENTER was sent yet
                if (want == want_join && std::memcmp(wire + header_size, code, room_code_size) != 0) break; // another room than asked for
                std::memcpy(code, wire + header_size, room_code_size);
                token = header.token;
                slot = header.a;
                self = me;
                table = seen;
                locked = (header.b & flag_locked) != 0;
                phase = RoomPhase::inside;
                reason = RoomReason::none;
                busy = false;
                last_answer_us = now;
                send_keep(now);
                return false;
            }
            case type_state: {
                RoomTable seen;
                const bool own_state = phase == RoomPhase::inside && header.token == token && header.a == slot;
                if (!own_state || size != room_state_size || (header.b & ~flag_locked) != 0 || !read_table(wire + header_size + 4, seen) || !seen.present[slot]) break;
                table = seen;
                self = seen.address[slot]; // it changes when the router gives this game a new mapping ("moved")
                locked = (header.b & flag_locked) != 0;
                last_answer_us = now;
                const std::uint32_t round_trip = static_cast<std::uint32_t>(now / 1000) - get32(wire + header_size);
                if (round_trip < 60'000) { // an echo of a stamp this game sent; 0 means "not measured", so a sample is at least 1
                    echo[echoes % echo_count] = static_cast<std::uint16_t>(round_trip == 0 ? 1 : round_trip);
                    ++echoes;
                }
                return false;
            }
            case type_forward: {
                const bool own_token = phase == RoomPhase::inside && header.token == token;
                if (!own_token || size < min_forward || size > max_wire) break;
                if (header.b != slot) break;
                if (header.a >= room_slots || header.a == slot) break;
                if (!table.present[header.a]) {
                    // The server passes on only what a member of this room sent, so this member is newer than the table
                    // here (it joined after the last STATE). Nothing is wrong: ask for the table now, five times a second at
                    // most, and let the sender repeat. Without an address to name the sender by, the datagram is dropped.
                    ++early;
                    if (table_asked_us == 0 || now - table_asked_us >= 200'000) {
                        table_asked_us = now;
                        send_keep(now);
                    }
                    return false;
                }
                from_slot = header.a;
                return true;
            }
            default: break;
        }
        ++refused;
        return false;
    }
};

RoomLink::RoomLink(const RoomLinkConfig& config, AddressLink& inner, Clock& clock) noexcept : impl_(new (std::nothrow) Impl(config, inner, clock)) {}
RoomLink::~RoomLink() { delete impl_; }

void RoomLink::create() noexcept {
    if (impl_ != nullptr) impl_->start(want_create);
}

void RoomLink::join(const std::string& code) noexcept {
    if (impl_ == nullptr || impl_->phase != RoomPhase::idle) return;
    if (code.size() != room_code_size || !valid_code(reinterpret_cast<const std::uint8_t*>(code.data()))) { impl_->close(RoomReason::no_room); return; }
    std::memcpy(impl_->code, code.data(), room_code_size);
    impl_->start(want_join);
}

void RoomLink::lock() noexcept {
    if (impl_ == nullptr || impl_->phase != RoomPhase::inside || impl_->slot != 0) return;
    impl_->lock_wanted = true;
    impl_->send_keep(impl_->clock.now_us());
}

void RoomLink::leave() noexcept {
    if (impl_ == nullptr || impl_->phase == RoomPhase::closed) return;
    if (impl_->phase == RoomPhase::inside) {
        std::uint8_t wire[header_size];
        write_header(wire, type_leave, static_cast<std::uint8_t>(impl_->slot), 0, impl_->token);
        for (unsigned copy = 0; copy < 3; ++copy) impl_->inner.send_to(impl_->config.server, wire, sizeof wire); // any one of them may be lost
    }
    impl_->close(RoomReason::left);
}

void RoomLink::poll() noexcept {
    if (impl_ == nullptr) return;
    // While asking there is no lobby that would call receive_from(): the answers are taken here. Bounded, and it stops at
    // the WELCOME, because what follows it may be for the lobby.
    for (unsigned taken = 0; taken < 64 && impl_->phase == RoomPhase::asking; ++taken) {
        std::uint8_t wire[max_wire + 1];
        Address from;
        const int size = impl_->inner.receive_from(from, wire, sizeof wire);
        if (size <= 0) break;
        unsigned from_slot = 0;
        if (from == impl_->config.server) impl_->on_server(wire, static_cast<std::size_t>(size), from_slot);
    }
    impl_->timers();
}

RoomStatus RoomLink::status() const noexcept {
    RoomStatus status;
    if (impl_ == nullptr) {
        status.phase = RoomPhase::closed;
        status.reason = RoomReason::no_answer;
        return status;
    }
    const Impl& impl = *impl_;
    status.phase = impl.phase;
    status.reason = impl.reason;
    status.server_version = impl.server_version;
    if (impl.token != 0) { // it is, or was, inside
        status.code.assign(reinterpret_cast<const char*>(impl.code), room_code_size); // short enough to need no allocation
        status.slot = impl.slot;
        status.self = impl.self;
        status.table = impl.table;
        status.locked = impl.locked;
    }
    std::uint16_t largest = 0;
    for (unsigned at = 0; at < echo_count && at < impl.echoes; ++at)
        if (impl.echo[at] > largest) largest = impl.echo[at];
    status.server_ping_ms = largest;
    status.requests_sent = impl.requests_sent;
    status.forwarded_out = impl.forwarded_out;
    status.forwarded_in = impl.forwarded_in;
    status.direct_out = impl.direct_out;
    status.direct_in = impl.direct_in;
    status.refused = impl.refused;
    status.early = impl.early;
    return status;
}

std::uint32_t RoomLink::token() const noexcept { return impl_ != nullptr ? impl_->token : 0; }

bool RoomLink::send_to(const Address& to, const std::uint8_t* data, std::size_t size) noexcept {
    if (impl_ == nullptr || data == nullptr || size == 0 || size > max_datagram) return false;
    Impl& impl = *impl_;
    // The lobby's probes ask "is there a path between us two", so they must not take the path through the server.
    if (size >= 6 && std::memcmp(data, lobby_magic, sizeof lobby_magic) == 0 && (data[5] == lobby_probe || data[5] == lobby_probe_ack)) {
        if (!impl.inner.send_to(to, data, size)) return false;
        ++impl.direct_out;
        return true;
    }
    if (impl.phase != RoomPhase::inside) return false;
    for (unsigned slot = 0; slot < room_slots; ++slot) {
        if (slot == impl.slot || !impl.table.present[slot] || !(impl.table.address[slot] == to)) continue;
        std::uint8_t wire[max_wire];
        write_header(wire, type_forward, static_cast<std::uint8_t>(impl.slot), static_cast<std::uint8_t>(slot), impl.token);
        std::memcpy(wire + header_size, data, size);
        if (!impl.inner.send_to(impl.config.server, wire, header_size + size)) return false;
        ++impl.forwarded_out;
        return true;
    }
    return false; // no member is at that address
}

int RoomLink::receive_from(Address& from, std::uint8_t* buffer, std::size_t capacity) noexcept {
    if (impl_ == nullptr || buffer == nullptr || capacity == 0) return -1;
    Impl& impl = *impl_;
    // Bounded: server messages are used up inside; the rest waits for the next call.
    for (unsigned taken = 0; taken < 64; ++taken) {
        std::uint8_t wire[max_wire + 1]; // one more: a datagram that is too large is seen as such
        Address source;
        const int received = impl.inner.receive_from(source, wire, sizeof wire);
        if (received <= 0) return received;
        const std::size_t size = static_cast<std::size_t>(received);
        const bool from_server = source == impl.config.server;
        if (!from_server) {
            // Straight from somewhere. Only a member of this room sends straight, and of the lobby's datagrams only its probes
            // (send_to): a JOIN, START or LEAVE that did not come through the server is not a member's, whatever its source.
            bool member = false;
            for (unsigned slot = 0; slot < room_slots; ++slot)
                member = member || (slot != impl.slot && impl.table.present[slot] && impl.table.address[slot] == source);
            const bool lobby = size >= sizeof lobby_magic && std::memcmp(wire, lobby_magic, sizeof lobby_magic) == 0;
            const bool probe = lobby && size >= 6 && (wire[5] == lobby_probe || wire[5] == lobby_probe_ack);
            if (impl.phase != RoomPhase::inside || !member || (lobby && !probe)) { ++impl.refused; continue; }
            ++impl.direct_in;
            const std::size_t copied = size < capacity ? size : capacity;
            std::memcpy(buffer, wire, copied);
            from = source;
            return static_cast<int>(copied);
        }
        unsigned from_slot = 0;
        if (!impl.on_server(wire, size, from_slot)) continue;
        ++impl.forwarded_in;
        const std::size_t content = size - header_size;
        const std::size_t copied = content < capacity ? content : capacity;
        std::memcpy(buffer, wire + header_size, copied);
        from = impl.table.address[from_slot];
        return static_cast<int>(copied);
    }
    return 0;
}

// ---- RoomProbe --------------------------------------------------------------------------------------------------------------

RoomProbe::RoomProbe(const RoomProbeConfig& config, AddressLink& inner, Clock& clock) noexcept : config_(config), inner_(inner), clock_(clock) {
    if (config_.nonce == 0 || config_.server.port == 0) { status_.result = RoomProbeResult::no_answer; return; } // nothing could ever answer
    began_us_ = clock_.now_us();
    send(began_us_);
}

void RoomProbe::send(std::uint64_t now) noexcept {
    std::uint8_t wire[room_hello_size] = {};
    room_wire::write_header(wire, room_wire::type_hello, room_wire::want_create, 0, config_.nonce);
    inner_.send_to(config_.server, wire, sizeof wire);
    sent_us_ = now;
}

void RoomProbe::poll() noexcept {
    using namespace room_wire;
    for (unsigned taken = 0; taken < 64 && status_.result == RoomProbeResult::asking; ++taken) {
        std::uint8_t wire[max_wire + 1];
        Address from;
        const int size = inner_.receive_from(from, wire, sizeof wire);
        if (size <= 0) break;
        Header header;
        if (!(from == config_.server) || !read_header(wire, static_cast<std::size_t>(size), header) || header.token != config_.nonce) continue;
        const bool refuse = header.type == type_refuse && static_cast<std::size_t>(size) == header_size;
        if (refuse && header.a == static_cast<std::uint8_t>(RoomReason::version) && header.b != room_version) {
            status_.server_version = header.b;
            status_.result = RoomProbeResult::other_version;
        } else if (header.version == room_version && (refuse || (header.type == type_challenge && static_cast<std::size_t>(size) == room_challenge_size))) {
            const std::uint64_t ms = (clock_.now_us() - sent_us_) / 1000; // "busy" is an answer too: the server is there
            status_.ping_ms = static_cast<std::uint16_t>(ms < 1 ? 1 : ms > 65535 ? 65535 : ms);
            status_.result = RoomProbeResult::reached;
        }
    }
    if (status_.result != RoomProbeResult::asking) return;
    const std::uint64_t now = clock_.now_us();
    if (now - began_us_ >= config_.give_up_us) status_.result = RoomProbeResult::no_answer;
    else if (now - sent_us_ >= config_.repeat_us) send(now);
}

// ---- RoomSessionLink --------------------------------------------------------------------------------------------------------

RoomSessionLink::RoomSessionLink(Link& inner, unsigned endpoints, unsigned self, const Routes& routes, const std::array<std::uint8_t, max_endpoints>& slot,
                                 std::uint32_t token, std::uint8_t block)
    : inner_(inner), endpoints_(endpoints), self_(self), routes_(routes), slot_(slot), token_(token), block_(block) {}

bool RoomSessionLink::send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept {
    if (data == nullptr || size == 0 || size > max_datagram || endpoints_ > max_endpoints || self_ >= endpoints_ || peer >= endpoints_ || peer == self_) return false;
    if (routes_.relayed(self_, peer)) {
        std::uint8_t wire[max_wire];
        write_header(wire, type_forward, slot_[self_], slot_[peer], token_);
        std::memcpy(wire + header_size, data, size);
        ++counters_.wrapped;
        return inner_.send(relay_peer, wire, size + header_size);
    }
    if (((block_ >> peer) & 1u) != 0) { // no path: lost, as far as the protocol can tell
        ++counters_.blocked;
        return true;
    }
    return inner_.send(peer, data, size);
}

int RoomSessionLink::receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept {
    if (buffer == nullptr || capacity == 0 || endpoints_ > max_endpoints || self_ >= endpoints_) return -1;
    // Take from the inner link until something is for the Endpoint (bounded: the rest waits for the next call).
    for (unsigned taken = 0; taken < 256; ++taken) {
        std::uint8_t wire[max_wire + 1]; // one more: a datagram that is too large is seen as such
        unsigned source = 0;
        const int received = inner_.receive(source, wire, sizeof wire);
        if (received <= 0) return 0;
        const std::size_t size = static_cast<std::size_t>(received);
        Header header;
        const bool envelope = read_header(wire, size, header);
        if (source == relay_peer) {
            if (!envelope || header.version != room_version) { ++counters_.refused; continue; }
            if (header.type == type_refuse && size == header_size && header.a == static_cast<std::uint8_t>(RoomReason::closed) && header.token == token_) {
                ++counters_.server_closed; // the session ends by its own silence rule; this says why
                continue;
            }
            // What the lobby left on its way when the session took the socket: the server's last STATE, a lobby datagram that
            // another member still repeats (a START, its acknowledgement). Neither is a fault and neither is for the Endpoint.
            if ((header.type == type_state || header.type == type_welcome) && header.token == token_) { ++counters_.lobby_late; continue; }
            if (header.type != type_forward || size < header_size + sizeof session_magic || size > max_wire) { ++counters_.refused; continue; }
            if (header.token != token_) { ++counters_.refused; continue; }
            if (header.b != slot_[self_]) { ++counters_.refused; continue; }
            // (A lobby datagram comes through the server whatever the session's route of that pair is: judged before the routes.)
            if (std::memcmp(wire + header_size, lobby_magic, sizeof lobby_magic) == 0) { ++counters_.lobby_late; continue; }
            unsigned sender = endpoints_;
            for (unsigned endpoint = 0; endpoint < endpoints_; ++endpoint)
                if (endpoint != self_ && slot_[endpoint] == header.a) { sender = endpoint; break; }
            if (sender == endpoints_) { ++counters_.refused; continue; }
            if (!routes_.relayed(self_, sender)) { ++counters_.refused; continue; }
            if (std::memcmp(wire + header_size, session_magic, sizeof session_magic) != 0) { ++counters_.refused; continue; }
            ++counters_.unwrapped;
            const std::size_t content = size - header_size;
            const std::size_t copied = content < capacity ? content : capacity;
            std::memcpy(buffer, wire + header_size, copied);
            peer = sender;
            return static_cast<int>(copied);
        }
        if (source >= endpoints_ || source == self_) continue;
        if (envelope) { ++counters_.refused; continue; } // an envelope is taken from the server only
        if (((block_ >> source) & 1u) != 0) { ++counters_.blocked; continue; }
        if (routes_.relayed(self_, source)) { ++counters_.stray_direct; continue; }
        if (size > max_datagram) continue; // not a datagram of the session protocol
        const std::size_t copied = size < capacity ? size : capacity;
        std::memcpy(buffer, wire, copied);
        peer = source;
        return static_cast<int>(copied);
    }
    return 0;
}

} // namespace sk2::net
