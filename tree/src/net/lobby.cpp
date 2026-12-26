// The netplay lobby (include/sk2_net_lobby.hpp).
//
// Wire, little-endian, every datagram: magic "SK2L" (4), version (1), type (1), body, CRC-32 of everything before it (4).
// Magic, version, type and the trailer keep their place in every later version, so that a refusal can always be read.
//   JOIN      (1)  nonce u32, echo_stamp u32, echo_hold_ms u16, found u8 (<= 3), found x { nonce u32, path u8, ping_ms u16 }
//                  (what the member's probes say about each other member: path 0 checking, 1 direct, 2 no direct path)
//   ROSTER    (2)  host_nonce u32, revision u16, stamp u32, count u8, you u8, input_delay u8 (bit 7: chosen automatically),
//                  count x { nonce u32, host u32, port u16, ping_ms u16 },
//                  then for every pair of members 1 <= a < b < count, a ascending, b ascending: { path u8, ping_ms u16 }
//   LEAVE     (3)  nonce u32, reason u8
//   START     (4)  host_nonce u32, nonce u32, members u8, you u8, port_owner i8 x 4, members x { host u32, port u16 },
//                  input_delay u8, period_us u32, window u8, hash_every u8, timeout_ms u16, connect_timeout_ms u16,
//                  aspect, hud, split, prologue (each: length u8 <= 15, printable ASCII),
//                  members x via u8 (bit b of entry a: a reaches b through the host), save_mode u8
//   START_ACK (5)  nonce u32, session_nonce u32
//   PROBE     (6)  host_nonce u32, nonce u32 (the sender), to u32 (the addressee's nonce), stamp u32 (the sender's clock, ms)
//   PROBE_ACK (7)  host_nonce u32, nonce u32 (the sender), to u32 (the prober's nonce), stamp u32 (the probe's, echoed)
// PROBE and PROBE_ACK travel between members; everything else between a member and the host.
// A datagram with trailing bytes, a count out of range or a field out of range is malformed and ignored.
#include "sk2_net_lobby.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace sk2::net {

std::string to_text(const Address& address) {
    return std::to_string(address.host >> 24) + "." + std::to_string((address.host >> 16) & 0xFF) + "." + std::to_string((address.host >> 8) & 0xFF) + "." +
           std::to_string(address.host & 0xFF) + ":" + std::to_string(address.port);
}

bool parse_address_text(const std::string& text, std::uint16_t default_port, Address& out) noexcept {
    std::uint32_t host = 0;
    std::size_t at = 0;
    for (unsigned octet = 0; octet < 4; ++octet) {
        std::uint32_t value = 0;
        std::size_t digits = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9' && digits < 3) { value = value * 10 + static_cast<std::uint32_t>(text[at] - '0'); ++at; ++digits; }
        if (digits == 0 || value > 255) return false;
        host = (host << 8) | value;
        if (octet < 3) {
            if (at >= text.size() || text[at] != '.') return false;
            ++at;
        }
    }
    std::uint32_t port = default_port;
    if (at < text.size()) {
        if (text[at] != ':') return false;
        ++at;
        port = 0;
        std::size_t digits = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9' && digits < 5) { port = port * 10 + static_cast<std::uint32_t>(text[at] - '0'); ++at; ++digits; }
        if (digits == 0 || at != text.size()) return false;
    }
    if (port == 0 || port > 65535) return false;
    out.host = host;
    out.port = static_cast<std::uint16_t>(port);
    return true;
}

bool parse_typed_address(const std::string& text, std::uint16_t default_port, Address& out, std::string* trimmed) {
    const char* const blanks = " \t\r\n\v\f";
    const std::size_t first = text.find_first_not_of(blanks);
    const std::string inner = first == std::string::npos ? std::string() : text.substr(first, text.find_last_not_of(blanks) - first + 1);
    if (trimmed != nullptr) *trimmed = inner;
    return parse_address_text(inner, default_port, out);
}

std::vector<std::uint32_t> lobby_address_order(std::vector<std::uint32_t> found, std::uint32_t route) {
    const auto loopback = [](std::uint32_t host) { return (host >> 24) == 127; };
    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    if (std::any_of(found.begin(), found.end(), [&](std::uint32_t host) { return !loopback(host); }))
        found.erase(std::remove_if(found.begin(), found.end(), loopback), found.end());
    const auto rank = [&](std::uint32_t host) { return is_tailscale(host) ? 0 : host == route ? 1 : 2; };
    std::stable_sort(found.begin(), found.end(), [&](std::uint32_t a, std::uint32_t b) { return rank(a) < rank(b); });
    return found;
}

const char* lobby_reason_text(LobbyReason reason) noexcept {
    switch (reason) {
        case LobbyReason::none: return "";
        case LobbyReason::left: return "left the lobby";
        case LobbyReason::host_cancelled: return "the host closed the lobby";
        case LobbyReason::kicked_timeout: return "the host no longer heard this game";
        case LobbyReason::lost_host: return "the host no longer answers";
        case LobbyReason::full: return "the lobby is full (4 players)";
        case LobbyReason::already_started: return "the host has started the game already";
        case LobbyReason::version: return "the other game is another version";
        case LobbyReason::start_timeout: return "a player did not answer the start";
    }
    return "";
}

const char* lobby_platform_text(std::uint8_t platform) noexcept {
    switch (platform) {
        case lobby_platform_windows: return "Windows";
        case lobby_platform_linux: return "Linux";
        case lobby_platform_macos: return "macOS";
        default: return "";
    }
}

std::uint64_t lobby_build_of(const std::string& executable_item) noexcept {
    std::uint64_t hash = 0xCBF29CE484222325ull; // FNV-1a, 64 bits
    for (const char byte : executable_item) hash = (hash ^ static_cast<std::uint8_t>(byte)) * 0x100000001B3ull;
    return hash;
}

namespace {

constexpr std::array<std::uint8_t, 4> magic{'S', 'K', '2', 'L'};
constexpr std::size_t header_size = 6, trailer_size = 4, max_message = 160;
enum class Type : std::uint8_t { join = 1, roster = 2, leave = 3, start = 4, start_ack = 5, probe = 6, probe_ack = 7 };

std::uint32_t crc32(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint32_t value = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        value ^= data[i];
        for (int bit = 0; bit < 8; ++bit) value = (value >> 1) ^ (0xEDB88320u & (0u - (value & 1u)));
    }
    return value ^ 0xFFFFFFFFu;
}

class Writer {
public:
    void u8(std::uint8_t value) noexcept { if (size_ < sizeof data_) data_[size_] = value; ++size_; }
    void u16(std::uint16_t value) noexcept { u8(static_cast<std::uint8_t>(value)); u8(static_cast<std::uint8_t>(value >> 8)); }
    void u32(std::uint32_t value) noexcept { u16(static_cast<std::uint16_t>(value)); u16(static_cast<std::uint16_t>(value >> 16)); }
    void u64(std::uint64_t value) noexcept { u32(static_cast<std::uint32_t>(value)); u32(static_cast<std::uint32_t>(value >> 32)); }
    void text(const std::string& value) noexcept {
        const std::size_t length = std::min(value.size(), lobby_max_text);
        u8(static_cast<std::uint8_t>(length));
        for (std::size_t i = 0; i < length; ++i) u8(static_cast<std::uint8_t>(value[i]));
    }
    void begin(Type type, unsigned version = lobby_version) noexcept {
        size_ = 0;
        for (const auto byte : magic) u8(byte);
        u8(static_cast<std::uint8_t>(version));
        u8(static_cast<std::uint8_t>(type));
    }
    // Appends the checksum. 0: the message did not fit (never, for a valid message).
    std::size_t finish() noexcept {
        if (size_ + trailer_size > sizeof data_) return 0;
        const std::uint32_t check = crc32(data_, size_);
        u32(check);
        return size_;
    }
    const std::uint8_t* data() const noexcept { return data_; }
private:
    std::uint8_t data_[max_message];
    std::size_t size_ = 0;
};

class Reader {
public:
    Reader(const std::uint8_t* data, std::size_t size) noexcept : data_(data), size_(size) {}
    std::uint8_t u8() noexcept {
        if (at_ >= size_) { ok_ = false; return 0; }
        return data_[at_++];
    }
    std::uint64_t u64() noexcept { const std::uint64_t low = u32(); return low | (static_cast<std::uint64_t>(u32()) << 32); }
    std::uint16_t u16() noexcept { const std::uint16_t low = u8(); return static_cast<std::uint16_t>(low | (u8() << 8)); }
    std::uint32_t u32() noexcept { const std::uint32_t low = u16(); return low | (static_cast<std::uint32_t>(u16()) << 16); }
    // A short printable text; anything else fails the read.
    std::string text() noexcept {
        const std::size_t length = u8();
        std::string value;
        if (length > lobby_max_text) { ok_ = false; return value; }
        for (std::size_t i = 0; i < length; ++i) {
            const std::uint8_t byte = u8();
            if (byte < 0x20 || byte > 0x7E) ok_ = false;
            value.push_back(static_cast<char>(byte));
        }
        return value;
    }
    bool at_end() const noexcept { return ok_ && at_ == size_; }
private:
    const std::uint8_t* data_;
    std::size_t size_, at_ = 0;
    bool ok_ = true;
};

// What one member says about another: the member's nonce, and the path its probes found.
struct Found {
    std::uint32_t nonce = 0;
    LobbyPair pair;
};

struct Message {
    Type type = Type::join;
    std::uint32_t nonce = 0;         // join, leave, start_ack, probe, probe_ack: the sender's run; start: the session's (in `start`)
    std::uint32_t host_nonce = 0;    // roster, start, probe, probe_ack
    std::uint32_t stamp = 0;         // roster: the host's clock in ms; join: the echo of the last one; probe, probe_ack: the prober's clock
    std::uint32_t to = 0;            // probe, probe_ack: the addressee's nonce
    std::uint16_t hold_ms = 0;       // join: how long the echoed stamp was held
    std::uint16_t revision = 0;
    std::uint8_t count = 0, you = 0, input_delay = 0;
    std::array<LobbyMember, lobby_max_members> member{};
    std::array<Found, lobby_max_members> found{}; // join
    unsigned found_count = 0;
    std::array<std::array<LobbyPair, lobby_max_members>, lobby_max_members> pair{}; // roster: [a][b] and [b][a]
    LobbyReason reason = LobbyReason::none;
    LobbyStart start;
    std::uint32_t session_nonce = 0; // start_ack
    std::uint64_t build = 0;         // join: the sender's build and platform (a roster has them in `member`)
    std::uint8_t platform = 0;
    bool any_build = false;          // join: the sender runs with the developer's override (LobbyConfig::any_build)
};

bool read_pair(std::uint8_t path, std::uint16_t ping_ms, LobbyPair& out) noexcept {
    if (path > static_cast<std::uint8_t>(LobbyPath::via_host)) return false;
    out.path = static_cast<LobbyPath>(path);
    out.ping_ms = ping_ms;
    return true;
}

enum class Parse : std::uint8_t { ok, malformed, foreign, version };

bool valid_start(const LobbyStart& s, unsigned you, bool room = false) noexcept {
    if (s.nonce == 0 || s.members < 2 || s.members > lobby_max_members || you >= s.members) return false;
    std::array<unsigned, lobby_max_members> owned{};
    for (const auto owner : s.port_owner) {
        if (owner == no_owner) continue;
        if (owner < 0 || static_cast<unsigned>(owner) >= s.members) return false;
        ++owned[static_cast<unsigned>(owner)];
    }
    for (unsigned k = 0; k < s.members; ++k) {
        if (owned[k] == 0) return false;
        if (k != 0 && s.address[k].port == 0) return false; // member 0 is the host: its entry is the receiver's business
    }
    return s.input_delay <= 8 && s.period_us >= 1000 && s.period_us <= 1'000'000 && s.window >= 1 && s.window <= 64 && s.hash_every >= 1 &&
           s.timeout_ms >= 1000 && s.prologue.size() <= lobby_max_text && s.pin_aspect.size() <= lobby_max_text && s.pin_hud.size() <= lobby_max_text &&
           s.pin_split.size() <= lobby_max_text && s.save_mode == 0 && valid_routes(s.routes, s.members, room);
}

// `room`: the lobby runs in a room of a relay server (LobbyConfig::room): its own version, and the wider forms of JOIN,
// ROSTER and START that go with every pair being probed.
Parse decode(const std::uint8_t* data, std::size_t size, Message& m, std::uint8_t& their_version, bool room = false) noexcept {
    if (data == nullptr || size < header_size + trailer_size || std::memcmp(data, magic.data(), magic.size()) != 0) return Parse::foreign;
    if (size > max_message) return Parse::malformed;
    const std::uint32_t check = data[size - 4] | (static_cast<std::uint32_t>(data[size - 3]) << 8) | (static_cast<std::uint32_t>(data[size - 2]) << 16) |
                                (static_cast<std::uint32_t>(data[size - 1]) << 24);
    if (crc32(data, size - trailer_size) != check) return Parse::malformed;
    their_version = data[4];
    if (their_version != (room ? lobby_room_version : lobby_version)) return Parse::version;
    Reader r(data + header_size, size - header_size - trailer_size);
    switch (data[5]) {
        case static_cast<std::uint8_t>(Type::join):
            m.type = Type::join;
            m.nonce = r.u32();
            m.stamp = r.u32();
            m.hold_ms = r.u16();
            m.found_count = r.u8();
            if (m.found_count > lobby_max_members - (room ? 1u : 2u)) return Parse::malformed;
            for (unsigned n = 0; n < m.found_count; ++n) {
                m.found[n].nonce = r.u32();
                const std::uint8_t path = r.u8();
                if (!read_pair(path, r.u16(), m.found[n].pair) || m.found[n].nonce == 0) return Parse::malformed;
            }
            m.build = r.u64();
            m.platform = r.u8();
            {
                const std::uint8_t any_build = r.u8();
                m.any_build = any_build != 0;
                return r.at_end() && m.nonce != 0 && m.platform <= lobby_platform_macos && any_build <= 1 ? Parse::ok : Parse::malformed;
            }
        case static_cast<std::uint8_t>(Type::roster):
            m.type = Type::roster;
            m.host_nonce = r.u32();
            m.revision = r.u16();
            m.stamp = r.u32();
            m.count = r.u8();
            m.you = r.u8();
            m.input_delay = r.u8();
            if (m.count < 1 || m.count > lobby_max_members || m.you >= m.count || (m.input_delay & 0x7Fu) > 8) return Parse::malformed;
            for (unsigned k = 0; k < m.count; ++k) {
                m.member[k].nonce = r.u32();
                m.member[k].address.host = r.u32();
                m.member[k].address.port = r.u16();
                m.member[k].ping_ms = r.u16();
            }
            for (unsigned a = room ? 0u : 1u; a < m.count; ++a)
                for (unsigned b = a + 1; b < m.count; ++b) {
                    const std::uint8_t path = r.u8();
                    if (!read_pair(path, r.u16(), m.pair[a][b])) return Parse::malformed;
                    m.pair[b][a] = m.pair[a][b];
                }
            for (unsigned k = 0; k < m.count; ++k) {
                m.member[k].build = r.u64();
                m.member[k].platform = r.u8();
                if (m.member[k].platform > lobby_platform_macos) return Parse::malformed;
            }
            return r.at_end() && m.host_nonce != 0 ? Parse::ok : Parse::malformed;
        case static_cast<std::uint8_t>(Type::leave): {
            m.type = Type::leave;
            m.nonce = r.u32();
            const std::uint8_t reason = r.u8();
            if (!r.at_end() || reason == 0 || reason > static_cast<std::uint8_t>(LobbyReason::start_timeout)) return Parse::malformed;
            m.reason = static_cast<LobbyReason>(reason);
            return Parse::ok;
        }
        case static_cast<std::uint8_t>(Type::start): {
            m.type = Type::start;
            LobbyStart& s = m.start;
            m.host_nonce = r.u32();
            s.nonce = r.u32();
            s.members = r.u8();
            m.you = r.u8();
            for (auto& owner : s.port_owner) owner = static_cast<std::int8_t>(r.u8());
            if (s.members < 2 || s.members > lobby_max_members) return Parse::malformed;
            for (unsigned k = 0; k < s.members; ++k) {
                s.address[k].host = r.u32();
                s.address[k].port = r.u16();
            }
            s.input_delay = r.u8();
            s.period_us = r.u32();
            s.window = r.u8();
            s.hash_every = r.u8();
            s.timeout_ms = r.u16();
            s.connect_timeout_ms = r.u16();
            s.pin_aspect = r.text();
            s.pin_hud = r.text();
            s.pin_split = r.text();
            s.prologue = r.text();
            for (unsigned k = 0; k < s.members; ++k) s.routes.via[k] = r.u8();
            s.save_mode = r.u8();
            const std::uint8_t any_build = r.u8();
            s.any_build = any_build != 0;
            return r.at_end() && m.host_nonce != 0 && m.you != 0 && any_build <= 1 && valid_start(s, m.you, room) ? Parse::ok : Parse::malformed;
        }
        case static_cast<std::uint8_t>(Type::start_ack):
            m.type = Type::start_ack;
            m.nonce = r.u32();
            m.session_nonce = r.u32();
            return r.at_end() && m.nonce != 0 && m.session_nonce != 0 ? Parse::ok : Parse::malformed;
        case static_cast<std::uint8_t>(Type::probe):
        case static_cast<std::uint8_t>(Type::probe_ack):
            m.type = static_cast<Type>(data[5]);
            m.host_nonce = r.u32();
            m.nonce = r.u32();
            m.to = r.u32();
            m.stamp = r.u32();
            return r.at_end() && m.host_nonce != 0 && m.nonce != 0 && m.to != 0 ? Parse::ok : Parse::malformed;
        default:
            return Parse::malformed;
    }
}

} // namespace

struct Lobby::Impl {
    LobbyConfig config;
    AddressLink& link;
    Clock& clock;
    LobbyRole role = LobbyRole::none;
    LobbyPhase phase = LobbyPhase::idle;
    LobbyReason reason = LobbyReason::none;
    std::uint64_t now = 0;

    struct Slot {
        LobbyMember member;
        std::uint64_t last_heard = 0;
        std::array<std::uint16_t, 8> pings{}; // host: the last round trips (one per JOIN repeat: two seconds)
        unsigned ping_count = 0, ping_next = 0;
        // Host: what this member's last JOIN said about the other members.
        std::array<Found, lobby_max_members> found{};
        unsigned found_count = 0;
        // Member: this program's probes of that member (of that nonce at that address).
        std::uint64_t probe_since = 0, answered_at = 0; // the first probe; the last answer (0: none yet)
        std::array<std::uint16_t, 8> probe_pings{};
        unsigned probe_count = 0, probe_next = 0;
        bool any_build = false; // host: the member's override, as its last JOIN said it
    };
    std::array<Slot, lobby_max_members> slots{};
    unsigned count = 0, self = 0;
    std::uint16_t revision = 0;
    std::uint8_t input_delay = 1; // host: its setting when that is a number; member: what the roster said
    bool delay_auto = false;      // host: the setting is lobby_delay_auto; member: the roster said so
    // How the members talk to each other: the host works it out from what they say (pair_now()), a member has it from the
    // roster. Host: as the last roster said it.
    std::array<std::array<LobbyPair, lobby_max_members>, lobby_max_members> pairs{};
    // Room mode (config.room): the lowest member a pair can have. In a direct lobby the host is reachable by definition
    // and pairs exist between members 1.. only; in a room the host's pairs are probed like the others.
    unsigned first() const noexcept { return config.room ? 0u : 1u; }
    unsigned wire() const noexcept { return config.room ? lobby_room_version : lobby_version; }
    std::uint32_t lobby_nonce() const noexcept { return role == LobbyRole::host ? config.nonce : host_nonce; }
    std::uint16_t relay_leg_ms = 0; // room mode, host: its own round trip to the relay server (0: not measured)
    // The way of two members through the relay, from their two round trips to the host. Through a host: their sum. Through
    // a server: both round trips contain the host's own leg to the server, which the pair does not travel.
    std::uint16_t through(std::uint16_t sum) const noexcept {
        if (!config.room || sum == 0) return sum;
        const std::uint32_t legs = 2u * relay_leg_ms;
        return static_cast<std::uint16_t>(sum > legs ? sum - legs : 1);
    }

    // What counts of the last round trips measured (up to eight: two seconds): their median, the upper one of an even number;
    // 0: none yet. A late answer or two says that a game stood still for a moment (it had just started, a device stalled its
    // main loop, the link had a burst), not how long the path is: it must not decide the input delay of a whole session, and
    // in a pair through the relay two of them must not add up. A path that is slow for a second or more does count. (Until
    // patch 58 this was the largest of the eight.)
    static std::uint16_t typical(std::array<std::uint16_t, 8> samples, unsigned count) noexcept {
        if (count == 0) return 0;
        std::sort(samples.begin(), samples.begin() + count);
        return samples[count / 2];
    }
    // Host: a member's round trip to it, of the last ones measured.
    std::uint16_t steady_ping(unsigned k) const noexcept { return typical(slots[k].pings, slots[k].ping_count); }
    static std::uint16_t sum_ms(std::uint32_t a, std::uint32_t b) noexcept { return a == 0 || b == 0 ? 0 : static_cast<std::uint16_t>(std::min<std::uint32_t>(a + b, 65535)); }
    const Found* found_by(unsigned k, std::uint32_t nonce) const noexcept {
        for (unsigned n = 0; n < slots[k].found_count; ++n)
            if (slots[k].found[n].nonce == nonce) return &slots[k].found[n];
        return nullptr;
    }
    // Host: how members a and b (both not the host) talk. Direct only when both found it so; through the host as soon as
    // one of them found no path; else not known yet. `steady`: with the median of the recent round trips instead of the
    // latest one (for the automatic delay).
    LobbyPair pair_now(unsigned a, unsigned b, bool steady = false) const noexcept {
        if (a == 0 || b == 0) { // room mode, the host and a member: the host's own probes, and what the member says about the host
            const unsigned k = a == 0 ? b : a;
            const LobbyPair mine = reach(k);
            const Found* theirs = found_by(k, slots[0].member.nonce);
            LobbyPair out;
            if (mine.path == LobbyPath::direct && theirs != nullptr && theirs->pair.path == LobbyPath::direct) {
                out.path = LobbyPath::direct;
                out.ping_ms = std::max(mine.ping_ms, theirs->pair.ping_ms);
                return out;
            }
            const bool blocked = mine.path == LobbyPath::via_host || (theirs != nullptr && theirs->pair.path == LobbyPath::via_host);
            out.path = blocked ? LobbyPath::via_host : LobbyPath::checking;
            out.ping_ms = steady ? steady_ping(k) : slots[k].member.ping_ms; // through the server: the round trip the host measures that way
            return out;
        }
        const Found* ab = found_by(a, slots[b].member.nonce);
        const Found* ba = found_by(b, slots[a].member.nonce);
        LobbyPair out;
        if (ab != nullptr && ba != nullptr && ab->pair.path == LobbyPath::direct && ba->pair.path == LobbyPath::direct) {
            out.path = LobbyPath::direct;
            out.ping_ms = std::max(ab->pair.ping_ms, ba->pair.ping_ms);
            return out;
        }
        const bool blocked = (ab != nullptr && ab->pair.path == LobbyPath::via_host) || (ba != nullptr && ba->pair.path == LobbyPath::via_host);
        out.path = blocked ? LobbyPath::via_host : LobbyPath::checking;
        out.ping_ms = through(steady ? sum_ms(steady_ping(a), steady_ping(b)) : sum_ms(slots[a].member.ping_ms, slots[b].member.ping_ms)); // the way through the relay
        return out;
    }
    // Host: the round trip of the slowest pair of the lobby, in ms (0: nothing measured), and whether one is not known yet.
    std::uint32_t worst_round_trip(bool& unmeasured) const noexcept {
        std::uint32_t worst_ms = 0;
        unmeasured = false;
        for (unsigned k = 1; k < count; ++k) {
            if (slots[k].ping_count == 0) unmeasured = true;
            worst_ms = std::max<std::uint32_t>(worst_ms, config.room ? pair_now(0, k, true).ping_ms : steady_ping(k));
        }
        for (unsigned a = 1; a < count; ++a)
            for (unsigned b = a + 1; b < count; ++b) {
                const LobbyPair pair = pair_now(a, b, true);
                if (pair.ping_ms == 0) unmeasured = true;
                worst_ms = std::max<std::uint32_t>(worst_ms, pair.ping_ms);
            }
        return worst_ms;
    }

    // The delay a start would carry now. Automatic: from the round trip of the slowest pair (host and member, two members
    // directly, two members through the host or the server), each taken as the median of its last measurements (typical());
    // while a pair has not been measured yet, 2 at least.
    std::uint8_t current_delay() const noexcept {
        if (role != LobbyRole::host || !delay_auto) return input_delay;
        bool unmeasured = false;
        const std::uint32_t worst_ms = worst_round_trip(unmeasured);
        unsigned delay = worst_ms != 0 ? auto_input_delay(worst_ms * 1000u, config.period_us) : 1;
        if (unmeasured && delay < 2) delay = 2;
        return static_cast<std::uint8_t>(delay);
    }

    // Member: what this program's probes say about member k.
    LobbyPair reach(unsigned k) const noexcept {
        const Slot& slot = slots[k];
        LobbyPair out;
        if (slot.answered_at != 0 && now - slot.answered_at <= config.reach_us) {
            out.path = LobbyPath::direct;
            out.ping_ms = typical(slot.probe_pings, slot.probe_count); // of the last answers, as for the host's round trips
        } else if (slot.probe_since != 0 && now - slot.probe_since >= config.reach_us) {
            out.path = LobbyPath::via_host;
        }
        return out;
    }
    bool test_blocked(unsigned k) const noexcept { return ((config.test_block >> k) & 1u) != 0; }
    // A member's build is not the host's (the host: as the members reported; a member: as the roster says). A start then
    // tells every member that the session does not compare the executable.
    bool mixed_builds() const noexcept {
        for (unsigned k = 1; k < count; ++k)
            if (slots[k].member.build != slots[0].member.build) return true;
        return false;
    }

    // Host.
    std::uint64_t roster_due = 0;
    std::uint8_t roster_delay = 0; // the delay the last roster said
    bool roster_dirty = false;
    LobbyStart start;
    std::uint64_t start_due = 0, start_deadline = 0;
    unsigned culprit = 0;
    std::uint64_t refusal_window = 0;
    unsigned refusals = 0;

    // Member.
    Address host_address;
    std::uint32_t host_nonce = 0;
    std::uint64_t join_due = 0, host_heard = 0, probe_due = 0;
    std::uint32_t echo_stamp = 0;
    std::uint64_t echo_at = 0;
    std::uint8_t their_version = 0;
    std::uint64_t other_versions = 0; // host: datagrams of another lobby version (their_version: the last one's)

    std::uint64_t requests_sent = 0, datagrams_received = 0, malformed = 0, foreign = 0, probes_sent = 0, probes_answered = 0;

    Impl(const LobbyConfig& c, AddressLink& l, Clock& k) noexcept : config(c), link(l), clock(k) {
        if (config.nonce == 0) config.nonce = 1;
    }

    void send(const Address& to, Writer& w) noexcept {
        const std::size_t size = w.finish();
        if (size != 0) link.send_to(to, w.data(), size);
    }
    void send_leave(const Address& to, LobbyReason why, unsigned times = 1) noexcept {
        Writer w;
        w.begin(Type::leave, wire());
        w.u32(config.nonce);
        w.u8(static_cast<std::uint8_t>(why));
        const std::size_t size = w.finish();
        for (unsigned i = 0; i < times && size != 0; ++i) link.send_to(to, w.data(), size);
    }
    // A refusal to somebody who is no member: bounded, so that the lobby is no amplifier for forged senders.
    void refuse(const Address& to, LobbyReason why) noexcept {
        if (now - refusal_window >= 1'000'000) { refusal_window = now; refusals = 0; }
        if (refusals++ < 8) send_leave(to, why);
    }
    void send_roster() noexcept {
        for (unsigned a = first(); a < count; ++a)
            for (unsigned b = a + 1; b < count; ++b) pairs[a][b] = pairs[b][a] = pair_now(a, b);
        for (unsigned k = 1; k < count; ++k) {
            Writer w;
            w.begin(Type::roster, wire());
            w.u32(config.nonce);
            w.u16(revision);
            w.u32(static_cast<std::uint32_t>(now / 1000));
            w.u8(static_cast<std::uint8_t>(count));
            w.u8(static_cast<std::uint8_t>(k));
            w.u8(static_cast<std::uint8_t>(current_delay() | (delay_auto ? 0x80u : 0u)));
            for (unsigned j = 0; j < count; ++j) {
                w.u32(slots[j].member.nonce);
                w.u32(slots[j].member.address.host);
                w.u16(slots[j].member.address.port);
                w.u16(slots[j].member.ping_ms);
            }
            for (unsigned a = first(); a < count; ++a)
                for (unsigned b = a + 1; b < count; ++b) {
                    w.u8(static_cast<std::uint8_t>(pairs[a][b].path));
                    w.u16(pairs[a][b].ping_ms);
                }
            for (unsigned j = 0; j < count; ++j) {
                w.u64(slots[j].member.build);
                w.u8(slots[j].member.platform);
            }
            send(slots[k].member.address, w);
        }
        roster_dirty = false;
        roster_delay = current_delay();
        roster_due = now + config.repeat_us;
    }
    void send_start(unsigned k) noexcept {
        Writer w;
        w.begin(Type::start, wire());
        w.u32(config.nonce);
        w.u32(start.nonce);
        w.u8(start.members);
        w.u8(static_cast<std::uint8_t>(k));
        for (const auto owner : start.port_owner) w.u8(static_cast<std::uint8_t>(owner));
        for (unsigned j = 0; j < start.members; ++j) {
            w.u32(start.address[j].host);
            w.u16(start.address[j].port);
        }
        w.u8(start.input_delay);
        w.u32(start.period_us);
        w.u8(start.window);
        w.u8(start.hash_every);
        w.u16(start.timeout_ms);
        w.u16(start.connect_timeout_ms);
        w.text(start.pin_aspect);
        w.text(start.pin_hud);
        w.text(start.pin_split);
        w.text(start.prologue);
        for (unsigned j = 0; j < start.members; ++j) w.u8(start.routes.via[j]);
        w.u8(start.save_mode);
        w.u8(start.any_build ? 1 : 0);
        send(slots[k].member.address, w);
    }
    void send_join() noexcept {
        Writer w;
        w.begin(Type::join, wire());
        w.u32(config.nonce);
        w.u32(echo_stamp);
        w.u16(echo_stamp == 0 ? 0 : static_cast<std::uint16_t>(std::min<std::uint64_t>((now - echo_at) / 1000, 65535)));
        // What the probes say about every other member (nothing before the first roster).
        unsigned others = 0;
        for (unsigned k = first(); k < count; ++k) others += k != self ? 1 : 0;
        w.u8(static_cast<std::uint8_t>(phase == LobbyPhase::open ? others : 0));
        for (unsigned k = first(); k < count && phase == LobbyPhase::open; ++k) {
            if (k == self) continue;
            const LobbyPair found = reach(k);
            w.u32(slots[k].member.nonce);
            w.u8(static_cast<std::uint8_t>(found.path));
            w.u16(found.ping_ms);
        }
        w.u64(config.build);
        w.u8(config.platform);
        w.u8(config.any_build ? 1 : 0);
        send(host_address, w);
        ++requests_sent;
        join_due = now + config.repeat_us;
    }
    void send_probe(Type type, unsigned k, std::uint32_t stamp) noexcept {
        Writer w;
        w.begin(type, wire());
        w.u32(lobby_nonce());
        w.u32(config.nonce);
        w.u32(slots[k].member.nonce);
        w.u32(stamp);
        send(slots[k].member.address, w);
    }
    // Member: one probe to every other member, every repeat interval.
    void send_probes() noexcept {
        for (unsigned k = first(); k < count; ++k) {
            if (k == self) continue;
            if (slots[k].probe_since == 0) slots[k].probe_since = now;
            if (test_blocked(k)) continue;
            send_probe(Type::probe, k, static_cast<std::uint32_t>(now / 1000));
            ++probes_sent;
        }
        probe_due = now + config.repeat_us;
    }
    void send_ack() noexcept {
        Writer w;
        w.begin(Type::start_ack, wire());
        w.u32(config.nonce);
        w.u32(start.nonce);
        send(host_address, w);
    }

    void close(LobbyReason why) noexcept {
        phase = LobbyPhase::closed;
        reason = why;
    }
    unsigned find(const Address& address) const noexcept {
        for (unsigned k = 1; k < count; ++k)
            if (slots[k].member.address == address) return k;
        return 0;
    }
    void remove(unsigned k) noexcept {
        for (unsigned j = k; j + 1 < count; ++j) slots[j] = slots[j + 1];
        slots[--count] = {};
        ++revision;
        roster_dirty = true;
    }
    // The host gives up a start: everybody is told, the lobby is over.
    void abort_start(unsigned who) noexcept {
        culprit = who;
        for (unsigned k = 1; k < count; ++k) send_leave(slots[k].member.address, LobbyReason::host_cancelled, 3);
        close(LobbyReason::start_timeout);
    }

    void on_host(const Address& from, const Message& m) noexcept {
        if (config.room && (m.type == Type::probe || m.type == Type::probe_ack)) { on_probe(from, m); return; } // in a room the host's pairs are probed too
        const unsigned k = find(from);
        switch (m.type) {
            case Type::join:
                if (phase == LobbyPhase::starting || phase == LobbyPhase::started) {
                    if (k != 0 && slots[k].member.nonce == m.nonce) slots[k].last_heard = now; // a member whose START is on its way
                    else refuse(from, LobbyReason::already_started);
                    return;
                }
                if (phase != LobbyPhase::open) return;
                if (k != 0) {
                    slots[k].last_heard = now;
                    if (slots[k].member.nonce != m.nonce) { // the program at that address was started again
                        slots[k].member.nonce = m.nonce;
                        slots[k].member.build = m.build;
                        slots[k].member.platform = m.platform;
                        slots[k].any_build = m.any_build;
                        slots[k].member.ping_ms = 0;
                        slots[k].ping_count = slots[k].ping_next = 0;
                        slots[k].found_count = 0;
                        slots[k].probe_since = slots[k].answered_at = 0; // room mode: the host's own probes of it begin again
                        slots[k].probe_count = slots[k].probe_next = 0;
                        ++revision;
                        roster_dirty = true;
                    } else {
                        Slot& slot = slots[k];
                        if (slot.member.build != m.build || slot.member.platform != m.platform) { // (a program does not change its build: kept exact all the same)
                            slot.member.build = m.build;
                            slot.member.platform = m.platform;
                            ++revision;
                            roster_dirty = true;
                        }
                        slot.any_build = m.any_build;
                        slot.found_count = m.found_count; // what its probes say now replaces what it said before
                        for (unsigned n = 0; n < m.found_count; ++n) slot.found[n] = m.found[n];
                        if (m.stamp != 0) { // round trip: now - stamp, less the time the member held the stamp
                            const std::uint32_t elapsed = static_cast<std::uint32_t>(now / 1000) - m.stamp;
                            if (elapsed >= m.hold_ms && elapsed - m.hold_ms < 10'000) {
                                const std::uint16_t ping = static_cast<std::uint16_t>(std::max<std::uint32_t>(1, elapsed - m.hold_ms));
                                slot.pings[slot.ping_next] = ping;
                                slot.ping_next = (slot.ping_next + 1) % static_cast<unsigned>(slot.pings.size());
                                if (slot.ping_count < slot.pings.size()) ++slot.ping_count;
                                if (ping != slot.member.ping_ms) { slot.member.ping_ms = ping; roster_dirty = true; }
                            }
                        }
                    }
                    return;
                }
                if (count >= lobby_max_members) { refuse(from, LobbyReason::full); return; }
                slots[count] = {};
                slots[count].member.nonce = m.nonce;
                slots[count].member.address = from;
                slots[count].member.build = m.build;
                slots[count].member.platform = m.platform;
                slots[count].any_build = m.any_build;
                slots[count].last_heard = now;
                ++count;
                ++revision;
                roster_dirty = true;
                return;
            case Type::leave:
                if (k == 0 || slots[k].member.nonce != m.nonce) { ++foreign; return; }
                if (phase == LobbyPhase::open) remove(k);
                else if (phase == LobbyPhase::starting) abort_start(k);
                return;
            case Type::start_ack:
                if (k == 0 || slots[k].member.nonce != m.nonce || phase != LobbyPhase::starting || m.session_nonce != start.nonce) { ++foreign; return; }
                slots[k].member.acknowledged = true;
                slots[k].last_heard = now;
                return;
            case Type::roster:
            case Type::start:
            case Type::probe:
            case Type::probe_ack:
                ++foreign; // a host's messages, or the members' probes of each other: not for a host
                return;
        }
    }

    // Member: a probe or its answer, from another member. Only inside this lobby and only between the nonces and addresses
    // of its roster: nobody else gets an answer.
    void on_probe(const Address& from, const Message& m) noexcept {
        if (phase != LobbyPhase::open || m.host_nonce != lobby_nonce() || m.to != config.nonce) { ++foreign; return; }
        unsigned k = lobby_max_members; // none
        for (unsigned j = first(); j < count && k == lobby_max_members; ++j)
            if (j != self && slots[j].member.nonce == m.nonce && slots[j].member.address == from) k = j;
        if (k == lobby_max_members) { ++foreign; return; }
        if (test_blocked(k)) return;
        if (m.type == Type::probe) { send_probe(Type::probe_ack, k, m.stamp); return; }
        const std::uint32_t elapsed = static_cast<std::uint32_t>(now / 1000) - m.stamp;
        if (elapsed >= 10'000) return;
        Slot& slot = slots[k];
        slot.answered_at = now;
        slot.probe_pings[slot.probe_next] = static_cast<std::uint16_t>(std::max<std::uint32_t>(1, elapsed));
        slot.probe_next = (slot.probe_next + 1) % static_cast<unsigned>(slot.probe_pings.size());
        if (slot.probe_count < slot.probe_pings.size()) ++slot.probe_count;
        ++probes_answered;
    }

    void on_member(const Address& from, const Message& m) noexcept {
        if (m.type == Type::probe || m.type == Type::probe_ack) { on_probe(from, m); return; }
        if (!(from == host_address)) { ++foreign; return; }
        switch (m.type) {
            case Type::roster:
                if (phase != LobbyPhase::joining && phase != LobbyPhase::open) return;
                if (m.member[m.you].nonce != config.nonce) { ++foreign; return; } // for an earlier run of this program
                {
                    const auto before = slots; // the probes of members that are still there go on
                    const unsigned before_count = count;
                    host_nonce = m.host_nonce;
                    revision = m.revision;
                    count = m.count;
                    self = m.you;
                    input_delay = m.input_delay & 0x7Fu;
                    delay_auto = (m.input_delay & 0x80u) != 0;
                    for (unsigned k = 0; k < lobby_max_members; ++k) slots[k] = {};
                    for (unsigned k = 0; k < count; ++k) slots[k].member = m.member[k];
                    slots[0].member.address = host_address; // the host is where this member reaches it
                    for (unsigned k = first(); k < count; ++k)
                        for (unsigned j = first(); j < before_count; ++j) {
                            if (before[j].member.nonce != slots[k].member.nonce || !(before[j].member.address == slots[k].member.address)) continue;
                            slots[k].probe_since = before[j].probe_since;
                            slots[k].answered_at = before[j].answered_at;
                            slots[k].probe_pings = before[j].probe_pings;
                            slots[k].probe_count = before[j].probe_count;
                            slots[k].probe_next = before[j].probe_next;
                        }
                    pairs = m.pair;
                }
                echo_stamp = m.stamp;
                echo_at = now;
                host_heard = now;
                phase = LobbyPhase::open;
                return;
            case Type::start:
                if (phase == LobbyPhase::started) { // a repeat: the acknowledgement was lost
                    if (m.start.nonce == start.nonce) send_ack();
                    return;
                }
                if (phase != LobbyPhase::joining && phase != LobbyPhase::open) return;
                if (host_nonce != 0 && m.host_nonce != host_nonce) { ++foreign; return; }
                start = m.start;
                start.address[0] = host_address;
                self = m.you;
                count = start.members;
                for (unsigned k = 0; k < lobby_max_members; ++k) {
                    const LobbyMember kept = slots[k].member;
                    slots[k] = {};
                    if (k < count) { slots[k].member = kept; slots[k].member.address = start.address[k]; }
                }
                input_delay = start.input_delay;
                phase = LobbyPhase::started;
                send_ack();
                return;
            case Type::leave:
                if (phase != LobbyPhase::joining && phase != LobbyPhase::open) return; // once started the session decides
                close(m.reason == LobbyReason::full || m.reason == LobbyReason::already_started || m.reason == LobbyReason::kicked_timeout ||
                      m.reason == LobbyReason::version ? m.reason : LobbyReason::host_cancelled);
                return;
            case Type::join:
            case Type::start_ack:
            case Type::probe:     // on_probe()
            case Type::probe_ack:
                ++foreign;
                return;
        }
    }

    void receive() noexcept {
        std::uint8_t buffer[512];
        for (unsigned handled = 0; handled < 64; ++handled) {
            Address from;
            const int size = link.receive_from(from, buffer, sizeof buffer);
            if (size <= 0) return;
            Message m;
            std::uint8_t version = 0;
            switch (decode(buffer, static_cast<std::size_t>(size), m, version, config.room)) {
                case Parse::foreign: ++foreign; continue;
                case Parse::malformed: ++malformed; continue;
                case Parse::version:
                    if (role == LobbyRole::host) {
                        ++other_versions;
                        their_version = version;
                        refuse(from, LobbyReason::version);
                    }
                    else if (role == LobbyRole::member && from == host_address && (phase == LobbyPhase::joining || phase == LobbyPhase::open)) {
                        their_version = version;
                        close(LobbyReason::version);
                    }
                    continue;
                case Parse::ok: break;
            }
            ++datagrams_received;
            if (role == LobbyRole::host) on_host(from, m);
            else if (role == LobbyRole::member) on_member(from, m);
        }
    }

    void timers() noexcept {
        if (role == LobbyRole::host) {
            if (phase == LobbyPhase::open) {
                for (unsigned k = 1; k < count;) {
                    if (now - slots[k].last_heard > config.silent_us) {
                        send_leave(slots[k].member.address, LobbyReason::kicked_timeout);
                        remove(k);
                    } else {
                        ++k;
                    }
                }
                // What the members found, or the delay that follows from it, has changed: every screen is told at once.
                if (!roster_dirty && current_delay() != roster_delay) roster_dirty = true;
                for (unsigned a = first(); a < count && !roster_dirty; ++a)
                    for (unsigned b = a + 1; b < count && !roster_dirty; ++b) roster_dirty = !(pair_now(a, b) == pairs[a][b]);
                if (roster_dirty || now >= roster_due) send_roster();
                if (config.room && now >= probe_due) send_probes(); // in a room the host probes every member, as they probe it
            } else if (phase == LobbyPhase::starting) {
                bool all = true;
                for (unsigned k = 1; k < count; ++k) all = all && slots[k].member.acknowledged;
                if (all) { phase = LobbyPhase::started; return; }
                if (now >= start_deadline) {
                    unsigned who = 1;
                    while (who < count && slots[who].member.acknowledged) ++who;
                    abort_start(who);
                    return;
                }
                if (now >= start_due) {
                    for (unsigned k = 1; k < count; ++k)
                        if (!slots[k].member.acknowledged) send_start(k);
                    start_due = now + config.start_repeat_us;
                }
            }
        } else if (role == LobbyRole::member) {
            if (phase == LobbyPhase::open && now - host_heard > config.silent_us) { close(LobbyReason::lost_host); return; }
            if ((phase == LobbyPhase::joining || phase == LobbyPhase::open) && now >= join_due) send_join();
            if (phase == LobbyPhase::open && now >= probe_due) send_probes();
        }
    }
};

Lobby::Lobby(const LobbyConfig& config, AddressLink& link, Clock& clock) noexcept : impl_(new (std::nothrow) Impl(config, link, clock)) {}
Lobby::~Lobby() { delete impl_; }

void Lobby::host(std::uint8_t input_delay) noexcept {
    if (impl_ == nullptr || impl_->role != LobbyRole::none) return;
    Impl& s = *impl_;
    s.now = s.clock.now_us();
    s.role = LobbyRole::host;
    s.phase = LobbyPhase::open;
    s.slots[0].member.nonce = s.config.nonce;
    s.slots[0].member.build = s.config.build;
    s.slots[0].member.platform = s.config.platform;
    s.count = 1;
    s.self = 0;
    s.delay_auto = input_delay == lobby_delay_auto;
    s.input_delay = s.delay_auto ? 1 : input_delay > 8 ? 8 : input_delay;
    s.roster_due = s.now;
}

void Lobby::join(const Address& host) noexcept {
    if (impl_ == nullptr || impl_->role != LobbyRole::none || host.port == 0) return;
    Impl& s = *impl_;
    s.now = s.clock.now_us();
    s.role = LobbyRole::member;
    s.phase = LobbyPhase::joining;
    s.host_address = host;
    s.join_due = s.now;
}

void Lobby::set_input_delay(std::uint8_t input_delay) noexcept {
    if (impl_ == nullptr || impl_->role != LobbyRole::host || impl_->phase != LobbyPhase::open) return;
    Impl& s = *impl_;
    const bool automatic = input_delay == lobby_delay_auto;
    if (!automatic && input_delay > 8) return;
    if (s.delay_auto == automatic && (automatic || s.input_delay == input_delay)) return;
    s.delay_auto = automatic;
    if (!automatic) s.input_delay = input_delay;
    s.roster_dirty = true;
}

void Lobby::set_relay_leg_ms(std::uint16_t leg_ms) noexcept {
    if (impl_ != nullptr) impl_->relay_leg_ms = leg_ms;
}

void Lobby::poll() noexcept {
    if (impl_ == nullptr || impl_->role == LobbyRole::none) return;
    Impl& s = *impl_;
    s.now = s.clock.now_us();
    s.receive();
    if (s.phase != LobbyPhase::closed) s.timers();
}

bool Lobby::start(const LobbyStart& base) noexcept {
    if (impl_ == nullptr) return false;
    Impl& s = *impl_;
    if (s.role != LobbyRole::host || s.phase != LobbyPhase::open || s.count < 2) return false;
    s.now = s.clock.now_us();
    LobbyStart start = base;
    // A pair of members talks directly only when both found that it can; one that is still being checked goes through the
    // host, which always works.
    start.routes = Routes{};
    for (unsigned a = s.first(); a < s.count; ++a)
        for (unsigned b = a + 1; b < s.count; ++b)
            if (s.pair_now(a, b).path != LobbyPath::direct) start.routes.set(a, b);
    start.nonce = (s.config.nonce * 2654435761u) ^ static_cast<std::uint32_t>(s.now) ^ (static_cast<std::uint32_t>(s.revision) << 16);
    if (start.nonce == 0) start.nonce = 1;
    start.members = static_cast<std::uint8_t>(s.count);
    start.input_delay = s.current_delay();
    // Decided here, from what the members reported, so that nobody sets anything: any build when a member's build is not the
    // host's; also when a program of the lobby runs with the developer's override (one program with it and one without
    // would refuse each other in the session over nothing).
    start.any_build = s.mixed_builds() || s.config.any_build;
    for (unsigned k = 1; k < s.count; ++k) start.any_build = start.any_build || s.slots[k].any_build;
    for (unsigned k = 0; k < lobby_max_members; ++k) {
        start.address[k] = k != 0 && k < s.count ? s.slots[k].member.address : Address{};
        s.slots[k].member.acknowledged = k == 0;
    }
    for (unsigned port = 0; port < port_count; ++port) start.port_owner[port] = port < s.count ? static_cast<std::int8_t>(port) : no_owner;
    if (!valid_start(start, 0, s.config.room)) return false;
    s.start = start;
    s.phase = LobbyPhase::starting;
    s.start_due = s.now;
    s.start_deadline = s.now + s.config.start_timeout_us;
    s.timers();
    return true;
}

void Lobby::leave() noexcept {
    if (impl_ == nullptr) return;
    Impl& s = *impl_;
    if (s.role == LobbyRole::host && (s.phase == LobbyPhase::open || s.phase == LobbyPhase::starting)) {
        for (unsigned k = 1; k < s.count; ++k) s.send_leave(s.slots[k].member.address, LobbyReason::host_cancelled, 3);
        s.close(LobbyReason::left);
    } else if (s.role == LobbyRole::member && (s.phase == LobbyPhase::joining || s.phase == LobbyPhase::open)) {
        s.send_leave(s.host_address, LobbyReason::left, 3);
        s.close(LobbyReason::left);
    }
}

LobbyStatus Lobby::status() const noexcept {
    LobbyStatus out;
    if (impl_ == nullptr) return out;
    const Impl& s = *impl_;
    out.role = s.role;
    out.phase = s.phase;
    out.reason = s.reason;
    out.self = s.self;
    out.members = s.count;
    for (unsigned k = 0; k < lobby_max_members; ++k) out.member[k] = s.slots[k].member;
    out.input_delay = s.role == LobbyRole::host && (s.phase == LobbyPhase::starting || s.phase == LobbyPhase::started) ? s.start.input_delay : s.current_delay();
    out.input_delay_auto = s.delay_auto;
    out.mixed_builds = s.mixed_builds();
    out.revision = s.revision;
    out.host = s.host_address;
    out.culprit = s.culprit;
    out.their_version = s.their_version;
    out.other_versions = s.other_versions;
    for (unsigned a = 1; a < s.count; ++a) {
        out.pair[0][a] = out.pair[a][0] = !s.config.room ? LobbyPair{LobbyPath::direct, s.slots[a].member.ping_ms} :
                                          s.role == LobbyRole::host ? s.pair_now(0, a) : s.pairs[0][a];
        out.worst_ping_ms = std::max(out.worst_ping_ms, out.pair[0][a].ping_ms);
        for (unsigned b = a + 1; b < s.count; ++b) {
            out.pair[a][b] = out.pair[b][a] = s.role == LobbyRole::host ? s.pair_now(a, b) : s.pairs[a][b];
            out.worst_ping_ms = std::max(out.worst_ping_ms, out.pair[a][b].ping_ms);
        }
        if ((s.role == LobbyRole::member || s.config.room) && a != s.self) out.reach[a] = s.reach(a);
    }
    if (s.config.room && s.role == LobbyRole::member && s.count > 0) out.reach[0] = s.reach(0);
    if (s.role == LobbyRole::host) { // as the automatic delay sees it: the slowest pair, each pair by the median of its last answers
        bool unmeasured = false;
        out.worst_ping_ms = static_cast<std::uint16_t>(std::min<std::uint32_t>(s.worst_round_trip(unmeasured), 65535));
    }
    out.probes_sent = s.probes_sent;
    out.probes_answered = s.probes_answered;
    out.requests_sent = s.requests_sent;
    out.datagrams_received = s.datagrams_received;
    out.malformed = s.malformed;
    out.foreign = s.foreign;
    return out;
}

const LobbyStart& Lobby::start_message() const noexcept {
    static const LobbyStart none;
    return impl_ != nullptr ? impl_->start : none;
}

} // namespace sk2::net
