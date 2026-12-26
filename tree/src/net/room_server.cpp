// Rooms on a relay server, the server's side (include/sk2_net_room.hpp): RoomServer.
//
// Everything is allocated once, in the constructor: rooms, members, the two indexes over the members and the table of
// source addresses are fixed arrays, so that no datagram, whoever sends it, makes the server allocate or grow. A datagram
// is answered by at most one datagram that is no larger, or passed on once at its own size, or dropped.
#include "room_wire.hpp"

#include <cstdio>
#include <cstring>
#include <new>
#include <vector>

namespace sk2::net {
namespace {

using namespace room_wire;

constexpr std::uint64_t second_us = 1'000'000;
constexpr std::uint64_t cookie_step_us = 8 * second_us; // a cookie is good for its step and the next: 8 to 16 s
constexpr std::uint64_t never = ~std::uint64_t{0};
constexpr unsigned source_sets = 256, source_ways = 4;  // source addresses remembered for the rate limits: 1024
constexpr unsigned poll_batch = 4096;                    // datagrams taken by one poll() before the timers get their turn
constexpr std::uint64_t domain_cookie = 1, domain_code = 2, domain_token = 3, domain_index = 4;

// SipHash-2-4 over three 64-bit words, keyed with the secret of this run: what cookies, room codes and member tokens are
// made from. A cookie is handed to anybody who asks, so the function must not give the key away.
class Keyed {
public:
    explicit Keyed(const std::array<std::uint32_t, 4>& secret) noexcept {
        k0_ = secret[0] | (static_cast<std::uint64_t>(secret[1]) << 32);
        k1_ = secret[2] | (static_cast<std::uint64_t>(secret[3]) << 32);
        if (k0_ == 0 && k1_ == 0) { // tests: a fixed secret
            k0_ = 0x736B32726F6F6D31ull;
            k1_ = 0x6669786564746573ull;
        }
    }
    std::uint64_t hash(std::uint64_t domain, std::uint64_t x, std::uint64_t y) const noexcept {
        std::uint64_t v0 = k0_ ^ 0x736F6D6570736575ull, v1 = k1_ ^ 0x646F72616E646F6Dull, v2 = k0_ ^ 0x6C7967656E657261ull, v3 = k1_ ^ 0x7465646279746573ull;
        const auto rotl = [](std::uint64_t value, unsigned bits) { return (value << bits) | (value >> (64 - bits)); };
        const auto round = [&]() {
            v0 += v1; v1 = rotl(v1, 13); v1 ^= v0; v0 = rotl(v0, 32);
            v2 += v3; v3 = rotl(v3, 16); v3 ^= v2;
            v0 += v3; v3 = rotl(v3, 21); v3 ^= v0;
            v2 += v1; v1 = rotl(v1, 17); v1 ^= v2; v2 = rotl(v2, 32);
        };
        const std::uint64_t words[4] = {domain, x, y, std::uint64_t{24} << 56}; // the last word: the length, as SipHash ends a message
        for (const std::uint64_t word : words) {
            v3 ^= word;
            round();
            round();
            v0 ^= word;
        }
        v2 ^= 0xFF;
        for (unsigned final_round = 0; final_round < 4; ++final_round) round();
        return v0 ^ v1 ^ v2 ^ v3;
    }

private:
    std::uint64_t k0_ = 0, k1_ = 0;
};

// A rate limit as one number: the time at which the bucket would be full again minus its size ("theoretical arrival
// time"). 0 is a full bucket, so a zeroed entry needs no initialisation. `burst` at once, then one per `interval_us`.
bool take(std::uint64_t& bucket, std::uint64_t now, std::uint64_t burst, std::uint64_t interval_us) noexcept {
    if (burst == 0) return false;
    const std::uint64_t base = bucket > now ? bucket : now;
    if (base - now > (burst - 1) * interval_us) return false;
    bucket = base + interval_us;
    return true;
}
std::uint64_t interval_of(unsigned per_second) noexcept { return per_second == 0 ? never / 2 : second_us / per_second; }

std::uint64_t key_of(const Address& address) noexcept { return (static_cast<std::uint64_t>(address.host) << 16) | address.port; }

// Member index by a 64-bit key (the member's address, or its token): open addressing with linear probing, sized at
// construction for twice the members there can ever be, so a look-up is a few steps and nothing is ever allocated.
class Index {
public:
    Index(std::size_t entries, const Keyed& keyed, std::uint64_t salt) : keyed_(keyed), salt_(salt) {
        std::size_t capacity = 16;
        while (capacity < entries * 2) capacity *= 2;
        cells_.resize(capacity);
        mask_ = capacity - 1;
    }
    int find(std::uint64_t key) const noexcept {
        for (std::size_t at = home(key);; at = (at + 1) & mask_) {
            if (!cells_[at].used) return -1;
            if (cells_[at].key == key) return static_cast<int>(cells_[at].value);
        }
    }
    void insert(std::uint64_t key, std::uint32_t value) noexcept { // the key is not in the table
        std::size_t at = home(key);
        while (cells_[at].used) at = (at + 1) & mask_;
        cells_[at] = Cell{key, value, true};
    }
    void erase(std::uint64_t key) noexcept {
        std::size_t hole = home(key);
        for (;; hole = (hole + 1) & mask_) {
            if (!cells_[hole].used) return;
            if (cells_[hole].key == key) break;
        }
        // Close the hole: every later cell of the run moves up unless its own home lies after the hole.
        for (std::size_t at = hole;;) {
            at = (at + 1) & mask_;
            if (!cells_[at].used) break;
            const std::size_t wanted = home(cells_[at].key);
            const bool stays = hole <= at ? (hole < wanted && wanted <= at) : (hole < wanted || wanted <= at);
            if (stays) continue;
            cells_[hole] = cells_[at];
            hole = at;
        }
        cells_[hole].used = false;
    }

private:
    struct Cell {
        std::uint64_t key = 0;
        std::uint32_t value = 0;
        bool used = false;
    };
    // Keyed, so that nobody can choose addresses that all land in one run of cells.
    std::size_t home(std::uint64_t key) const noexcept { return static_cast<std::size_t>(keyed_.hash(domain_index, salt_, key)) & mask_; }
    const Keyed& keyed_;
    std::uint64_t salt_;
    std::vector<Cell> cells_;
    std::size_t mask_ = 0;
};

struct Member {
    bool present = false;
    Address address;
    std::uint32_t token = 0;
    std::uint32_t nonce = 0;      // of the ENTER that made it: a repeated ENTER is recognised by it
    std::uint8_t want = 0;
    std::uint64_t heard_us = 0;
    std::uint64_t forward_bucket = 0;
};

struct Room {
    bool used = false, locked = false;
    std::uint8_t code[room_code_size] = {};
    unsigned count = 0;
    std::uint64_t active_us = 0; // the last KEEP or FWD of any member
};

// What is remembered of a source address (the host alone: ports are free to choose) for the rate limits.
struct Source {
    bool used = false;
    std::uint32_t host = 0;
    std::uint64_t seen_us = 0;
    std::uint64_t enter_bucket = 0, refusal_bucket = 0;
};

unsigned whole_seconds(std::uint64_t us) noexcept { return static_cast<unsigned>((us + second_us / 2) / second_us); }

} // namespace

struct RoomServer::Impl {
    Impl(const RoomServerConfig& config_, AddressLink& link_, Clock& clock_)
        : config(config_), link(link_), clock(clock_), keyed(config_.secret),
          max_rooms(config_.max_rooms < 1 ? 1 : config_.max_rooms > 4096 ? 4096 : config_.max_rooms), rooms(max_rooms), members(std::size_t{max_rooms} * room_slots),
          by_address(members.size(), keyed, 1), by_token(members.size(), keyed, 2), sources(std::size_t{source_sets} * source_ways) {
        test_code_left = config.test_code.size() == room_code_size && valid_code(reinterpret_cast<const std::uint8_t*>(config.test_code.data()));
    }

    const RoomServerConfig config;
    AddressLink& link;
    Clock& clock;
    const Keyed keyed;
    const unsigned max_rooms;
    std::vector<Room> rooms;
    std::vector<Member> members; // room r, slot s: members[r * room_slots + s]
    Index by_address, by_token;
    std::vector<Source> sources;
    std::uint64_t wrong_code_bucket = 0;
    std::uint64_t code_serial = 0, token_serial = 0;
    bool test_code_left = false;
    std::uint64_t next_timer_us = never; // no member or room can be due before
    RoomServerCounters counters;
    std::function<void(const RoomEvent&)> sink;

    // ---- small things ---------------------------------------------------------------------------------------------------

    void event(const char* kind, const Room& room, unsigned slot, const char* text, const Address* address = nullptr) noexcept {
        if (!sink) return;
        try { // a console line must never end the server
            RoomEvent line;
            line.kind = kind;
            line.code.assign(reinterpret_cast<const char*>(room.code), room_code_size);
            line.slot = slot;
            line.text = text;
            if (address != nullptr) {
                char number[32];
                std::snprintf(number, sizeof number, "%u.%u.%u.%u:%u", static_cast<unsigned>(address->host >> 24), static_cast<unsigned>((address->host >> 16) & 0xFF),
                              static_cast<unsigned>((address->host >> 8) & 0xFF), static_cast<unsigned>(address->host & 0xFF), static_cast<unsigned>(address->port));
                line.text += number;
            }
            sink(line);
        } catch (...) {
        }
    }

    void refuse(std::uint64_t& cause) noexcept {
        ++cause;
        ++counters.refused;
    }

    Source& source_of(std::uint32_t host, std::uint64_t now) noexcept {
        Source* set = &sources[(static_cast<std::size_t>(keyed.hash(domain_index, 3, host)) % source_sets) * source_ways];
        Source* oldest = set;
        for (unsigned way = 0; way < source_ways; ++way) {
            if (set[way].used && set[way].host == host) {
                set[way].seen_us = now;
                return set[way];
            }
            if (!set[way].used || (oldest->used && set[way].seen_us < oldest->seen_us)) oldest = &set[way];
        }
        // Not remembered: it takes the place of the one not seen for the longest time, with full buckets. A flood of
        // forged sources can so make the server forget a real one, which only gives that one its allowance back.
        *oldest = Source{};
        oldest->used = true;
        oldest->host = host;
        oldest->seen_us = now;
        return *oldest;
    }

    // REFUSE, 12 bytes: never larger than what it answers. To a sender that is no member: a few per second per source.
    void send_refusal(const Address& to, RoomReason reason, std::uint32_t token) noexcept {
        std::uint8_t wire[header_size];
        write_header(wire, type_refuse, static_cast<std::uint8_t>(reason), static_cast<std::uint8_t>(room_version), token);
        link.send_to(to, wire, sizeof wire);
    }
    void refusal(const Address& to, RoomReason reason, std::uint32_t token, std::uint64_t now) noexcept {
        if (!take(source_of(to.host, now).refusal_bucket, now, config.refusals_per_second, interval_of(config.refusals_per_second))) return;
        send_refusal(to, reason, token);
    }

    std::uint32_t cookie_of(const Address& from, std::uint32_t nonce, std::uint8_t want, std::uint64_t step) const noexcept {
        const std::uint64_t hash = keyed.hash(domain_cookie ^ (step << 8), key_of(from), (static_cast<std::uint64_t>(nonce) << 8) | want);
        return static_cast<std::uint32_t>(hash ^ (hash >> 32));
    }

    void send_challenge(const Address& to, std::uint32_t nonce, std::uint8_t want, std::uint64_t now) noexcept {
        std::uint8_t wire[room_challenge_size];
        write_header(wire, type_challenge, 0, 0, nonce);
        put32(wire + header_size, cookie_of(to, nonce, want, now / cookie_step_us));
        link.send_to(to, wire, sizeof wire);
        ++counters.challenges;
    }

    RoomTable table_of(unsigned room) const noexcept {
        RoomTable table;
        for (unsigned slot = 0; slot < room_slots; ++slot) {
            const Member& member = members[room * room_slots + slot];
            table.present[slot] = member.present;
            if (member.present) table.address[slot] = member.address;
        }
        return table;
    }

    void send_welcome(unsigned index) noexcept {
        const Member& member = members[index];
        const Room& room = rooms[index / room_slots];
        std::uint8_t wire[room_welcome_size];
        write_header(wire, type_welcome, static_cast<std::uint8_t>(index % room_slots), room.locked ? flag_locked : std::uint8_t{0}, member.token);
        std::memcpy(wire + header_size, room.code, room_code_size);
        write_address(wire + header_size + room_code_size, member.address);
        write_table(wire + header_size + room_code_size + 6, table_of(index / room_slots));
        link.send_to(member.address, wire, sizeof wire);
    }

    // ---- rooms and members ----------------------------------------------------------------------------------------------

    int room_with(const std::uint8_t* code) const noexcept {
        for (unsigned room = 0; room < max_rooms; ++room)
            if (rooms[room].used && std::memcmp(rooms[room].code, code, room_code_size) == 0) return static_cast<int>(room);
        return -1;
    }

    void new_code(std::uint8_t* code) noexcept {
        if (test_code_left) {
            test_code_left = false;
            std::memcpy(code, config.test_code.data(), room_code_size);
            if (room_with(code) < 0) return;
        }
        do { // 30^8 codes and at most 4096 rooms: the second round is already rare
            std::uint64_t hash = keyed.hash(domain_code, ++code_serial, 0);
            for (std::size_t at = 0; at < room_code_size; ++at) {
                code[at] = static_cast<std::uint8_t>(room_code_alphabet[hash % (sizeof room_code_alphabet - 1)]);
                hash /= sizeof room_code_alphabet - 1;
            }
        } while (room_with(code) >= 0);
    }

    std::uint32_t new_token() noexcept {
        for (;;) { // not zero, and no other member's
            const std::uint32_t token = static_cast<std::uint32_t>(keyed.hash(domain_token, ++token_serial, 0) >> 16);
            if (token != 0 && by_token.find(token) < 0) return token;
        }
    }

    void due_by(std::uint64_t when) noexcept {
        if (when < next_timer_us) next_timer_us = when;
    }

    unsigned add_member(unsigned room, unsigned slot, const Address& from, std::uint32_t nonce, std::uint8_t want, std::uint64_t now) noexcept {
        const unsigned index = room * room_slots + slot;
        Member& member = members[index];
        member = Member{};
        member.present = true;
        member.address = from;
        member.token = new_token();
        member.nonce = nonce;
        member.want = want;
        member.heard_us = now;
        by_address.insert(key_of(from), index);
        by_token.insert(member.token, index);
        ++rooms[room].count;
        rooms[room].active_us = now;
        ++counters.members;
        ++counters.members_joined;
        due_by(now + (config.open_silent_us < config.idle_us ? config.open_silent_us : config.idle_us));
        return index;
    }

    void forget_member(unsigned index) noexcept {
        Member& member = members[index];
        by_address.erase(key_of(member.address));
        by_token.erase(member.token);
        member = Member{};
        --rooms[index / room_slots].count;
        --counters.members;
    }

    void close_room(unsigned room, const char* why) noexcept {
        for (unsigned slot = 0; slot < room_slots; ++slot)
            if (members[room * room_slots + slot].present) forget_member(room * room_slots + slot);
        event("room closed", rooms[room], 0, why);
        rooms[room] = Room{};
        --counters.rooms;
        ++counters.rooms_closed;
    }

    // A member goes: by LEAVE, by silence, or by entering again. The room follows when it was its host's before the lock,
    // or when nobody is left.
    void drop_member(unsigned index, const char* why, const char* why_room) noexcept {
        const unsigned room = index / room_slots, slot = index % room_slots;
        const bool host_of_open_room = slot == 0 && !rooms[room].locked;
        forget_member(index);
        event("player left", rooms[room], slot, why);
        if (host_of_open_room) close_room(room, why_room);
        else if (rooms[room].count == 0) close_room(room, "everybody left");
    }

    // The member that KEEP, FWD or LEAVE names with (slot, token), seen from `from`. -1: none. `elsewhere`: it is a member,
    // but its datagrams came from another address so far.
    int sender(const Address& from, unsigned slot, std::uint32_t token, bool& elsewhere) const noexcept {
        elsewhere = false;
        const int here = by_address.find(key_of(from));
        if (here >= 0) { // a member's address: it speaks for that member only
            const unsigned index = static_cast<unsigned>(here);
            if (index % room_slots != slot) return -1;
            if (members[index].token != token) return -1;
            return here;
        }
        if (token == 0) return -1;
        const int named = by_token.find(token);
        if (named < 0 || static_cast<unsigned>(named) % room_slots != slot) return -1;
        elsewhere = true;
        return named;
    }

    void move_member(unsigned index, const Address& to) noexcept {
        Member& member = members[index];
        by_address.erase(key_of(member.address));
        member.address = to;
        by_address.insert(key_of(to), index);
        ++counters.members_moved;
        event("player moved", rooms[index / room_slots], index % room_slots, "to ", &to);
    }

    // ---- the datagrams --------------------------------------------------------------------------------------------------

    // HELLO and ENTER share one bucket per source address. False: over the limit (answered "busy" while that is allowed).
    bool may_enter(const Address& from, std::uint32_t nonce, std::uint64_t now) noexcept {
        if (take(source_of(from.host, now).enter_bucket, now, config.enter_burst, second_us)) return true;
        refuse(counters.limited);
        refusal(from, RoomReason::busy, nonce, now);
        return false;
    }

    void on_hello(const Address& from, const Header& header, const std::uint8_t* wire, std::size_t size, std::uint64_t now) noexcept {
        const bool create = header.a == want_create;
        if (size != room_hello_size || (!create && header.a != want_join) || header.b != 0 || header.token == 0 ||
            !(create ? all_zero(wire + header_size, room_code_size) : valid_code(wire + header_size)) ||
            !all_zero(wire + header_size + room_code_size, room_hello_size - header_size - room_code_size)) {
            refuse(counters.foreign);
            return;
        }
        if (!may_enter(from, header.token, now)) return;
        send_challenge(from, header.token, header.a, now); // 16 bytes for 64, and nothing is remembered
    }

    void on_enter(const Address& from, const Header& header, const std::uint8_t* wire, std::size_t size, std::uint64_t now) noexcept {
        const bool create = header.a == want_create;
        const std::uint8_t* code = wire + header_size + 4;
        if (size != room_hello_size || (!create && header.a != want_join) || header.b != 0 || header.token == 0 ||
            !(create ? all_zero(code, room_code_size) : valid_code(code)) ||
            !all_zero(code + room_code_size, room_hello_size - header_size - 4 - room_code_size)) {
            refuse(counters.foreign);
            return;
        }
        if (!may_enter(from, header.token, now)) return;
        const std::uint32_t cookie = get32(wire + header_size);
        const std::uint64_t step = now / cookie_step_us;
        const bool cookie_good = cookie == cookie_of(from, header.token, header.a, step) || (step > 0 && cookie == cookie_of(from, header.token, header.a, step - 1));
        if (!cookie_good) { // forged, or it aged while the game waited: a fresh one lets a real game go on
            refuse(counters.bad_cookie);
            send_challenge(from, header.token, header.a, now);
            return;
        }
        if (const int existing = by_address.find(key_of(from)); existing >= 0) {
            const unsigned index = static_cast<unsigned>(existing);
            Member& member = members[index];
            if (member.nonce == header.token && member.want == header.a && (create || std::memcmp(rooms[index / room_slots].code, code, room_code_size) == 0)) {
                member.heard_us = now; // the same request again: its WELCOME was lost, or is still on its way
                send_welcome(index);
                return;
            }
            ++counters.members_left;
            drop_member(index, "entered again", "the host entered again"); // one address is one member
        }
        if (create) {
            if (counters.rooms >= max_rooms) {
                refuse(counters.turned_away);
                refusal(from, RoomReason::server_full, header.token, now);
                return;
            }
            unsigned room = 0;
            while (room < max_rooms && rooms[room].used) ++room;
            if (room == max_rooms) return;
            rooms[room] = Room{};
            new_code(rooms[room].code); // before the room counts as used: the code must differ from every OTHER room's
            rooms[room].used = true;
            ++counters.rooms;
            ++counters.rooms_opened;
            const unsigned index = add_member(room, 0, from, header.token, header.a, now);
            event("room opened", rooms[room], 0, "by ", &from);
            send_welcome(index);
            return;
        }
        const int found = room_with(code);
        if (found < 0) {
            // All wrong codes together are answered only so often: beyond that a guesser learns nothing, not even "no".
            if (!take(wrong_code_bucket, now, config.wrong_codes_per_second, interval_of(config.wrong_codes_per_second))) {
                refuse(counters.limited);
                return;
            }
            refuse(counters.wrong_code);
            send_refusal(from, RoomReason::no_room, header.token);
            return;
        }
        const unsigned room = static_cast<unsigned>(found);
        if (rooms[room].locked) {
            refuse(counters.turned_away);
            refusal(from, RoomReason::started, header.token, now);
            return;
        }
        if (rooms[room].count >= room_slots) {
            refuse(counters.turned_away);
            refusal(from, RoomReason::full, header.token, now);
            return;
        }
        unsigned slot = 0;
        while (slot < room_slots && members[room * room_slots + slot].present) ++slot;
        if (slot == room_slots) return;
        const unsigned index = add_member(room, slot, from, header.token, header.a, now);
        event("player joined", rooms[room], slot, "from ", &from);
        send_welcome(index);
    }

    // The member a KEEP or FWD is from, moved to `from` when it came from a new address. -1: counted and answered "closed"
    // (a member of a room that has ended learns it so; anybody else gets 12 bytes for at least 13, a few times a second).
    int member_for(const Address& from, const Header& header, std::uint64_t now) noexcept {
        bool elsewhere = false;
        const int index = sender(from, header.a, header.token, elsewhere);
        if (index < 0) {
            refuse(counters.not_member);
            refusal(from, RoomReason::closed, header.token, now);
            return -1;
        }
        if (elsewhere) move_member(static_cast<unsigned>(index), from);
        members[static_cast<unsigned>(index)].heard_us = now;
        rooms[static_cast<unsigned>(index) / room_slots].active_us = now;
        return index;
    }

    void on_keep(const Address& from, const Header& header, const std::uint8_t* wire, std::size_t size, std::uint64_t now) noexcept {
        if (size != room_keep_size || header.a >= room_slots || (header.b & ~flag_locked) != 0 || !all_zero(wire + header_size + 4, room_keep_size - header_size - 4)) {
            refuse(counters.foreign);
            return;
        }
        const int found = member_for(from, header, now);
        if (found < 0) return;
        const unsigned index = static_cast<unsigned>(found), room = index / room_slots;
        if ((header.b & flag_locked) != 0 && header.a == 0 && !rooms[room].locked) {
            rooms[room].locked = true; // for good: the game is starting
            unsigned players = 0;
            for (unsigned slot = 0; slot < room_slots; ++slot) players += members[room * room_slots + slot].present ? 1u : 0u;
            char with[32];
            std::snprintf(with, sizeof with, "with %u player%s", players, players == 1 ? "" : "s");
            event("game started", rooms[room], 0, with);
        }
        std::uint8_t reply[room_state_size];
        write_header(reply, type_state, header.a, rooms[room].locked ? flag_locked : std::uint8_t{0}, members[index].token);
        std::memcpy(reply + header_size, wire + header_size, 4); // the stamp, echoed
        write_table(reply + header_size + 4, table_of(room));
        link.send_to(members[index].address, reply, sizeof reply);
    }

    void on_forward(const Address& from, const Header& header, std::uint8_t* wire, std::size_t size, std::uint64_t now) noexcept {
        if (size < min_forward) {
            refuse(counters.foreign);
            return;
        }
        const int found = member_for(from, header, now);
        if (found < 0) return;
        const unsigned index = static_cast<unsigned>(found), room = index / room_slots;
        if (!take(members[index].forward_bucket, now, config.forward_per_second, interval_of(config.forward_per_second))) {
            refuse(counters.limited);
            return;
        }
        if (header.b >= room_slots || header.b == header.a) {
            refuse(counters.bad_target);
            return;
        }
        const Member& target = members[room * room_slots + header.b]; // a slot of the sender's own room, and of no other
        if (!target.present) {
            refuse(counters.bad_target);
            return;
        }
        put32(wire + 8, target.token); // the receiver knows its own token and nobody else's
        if (!link.send_to(target.address, wire, size)) return;
        ++counters.forwarded;
        counters.forwarded_bytes += size;
    }

    void on_leave(const Address& from, const Header& header, std::size_t size) noexcept {
        if (size != header_size || header.a >= room_slots || header.b != 0) {
            refuse(counters.foreign);
            return;
        }
        bool elsewhere = false;
        const int index = sender(from, header.a, header.token, elsewhere);
        // A LEAVE that names no member is the second or third copy of one that was obeyed (it is sent three times), or comes
        // from nobody: there is nothing to do and nothing to answer, and it is no refusal an operator should see.
        if (index < 0) {
            ++counters.leaves_late;
            return;
        }
        ++counters.members_left;
        drop_member(static_cast<unsigned>(index), "", "the host left");
    }

    void handle(const Address& from, std::uint8_t* wire, std::size_t size, std::uint64_t now) noexcept {
        ++counters.datagrams;
        Header header;
        if (size > max_wire || !read_header(wire, size, header)) {
            refuse(counters.foreign);
            return;
        }
        if (header.version != room_version) { // said before anything else is read: a later version may lay the rest out differently
            refuse(counters.wrong_version);
            refusal(from, RoomReason::version, header.token, now);
            return;
        }
        switch (header.type) {
            case type_hello: on_hello(from, header, wire, size, now); break;
            case type_enter: on_enter(from, header, wire, size, now); break;
            case type_keep: on_keep(from, header, wire, size, now); break;
            case type_forward: on_forward(from, header, wire, size, now); break;
            case type_leave: on_leave(from, header, size); break;
            default: refuse(counters.foreign); break; // a type only the server sends, or none
        }
    }

    // ---- timers ---------------------------------------------------------------------------------------------------------

    void timers(std::uint64_t now) noexcept {
        if (now < next_timer_us) return;
        // Deadlines only ever move later (a KEEP, a lock), so the earliest one found here is when to look again.
        next_timer_us = never;
        char text[64];
        for (unsigned room = 0; room < max_rooms; ++room) {
            if (!rooms[room].used) continue;
            if (now - rooms[room].active_us >= config.idle_us) {
                std::snprintf(text, sizeof text, "nothing passed for %u s", whole_seconds(config.idle_us));
                close_room(room, text);
                continue;
            }
            for (unsigned slot = 0; slot < room_slots && rooms[room].used; ++slot) {
                const unsigned index = room * room_slots + slot;
                if (!members[index].present) continue;
                const std::uint64_t limit = rooms[room].locked ? config.locked_silent_us : config.open_silent_us;
                if (now - members[index].heard_us >= limit) {
                    char text_room[64];
                    std::snprintf(text, sizeof text, "not heard for %u s", whole_seconds(limit));
                    std::snprintf(text_room, sizeof text_room, "the host was not heard for %u s", whole_seconds(limit));
                    ++counters.members_expired;
                    drop_member(index, text, text_room);
                } else {
                    due_by(members[index].heard_us + limit);
                }
            }
            if (rooms[room].used) due_by(rooms[room].active_us + config.idle_us);
        }
    }
};

RoomServer::RoomServer(const RoomServerConfig& config, AddressLink& link, Clock& clock) : impl_(new Impl(config, link, clock)) {}
RoomServer::~RoomServer() { delete impl_; }

void RoomServer::poll() noexcept {
    Impl& impl = *impl_;
    for (unsigned taken = 0; taken < poll_batch; ++taken) {
        std::uint8_t wire[max_wire + 1]; // one more: a datagram that is too large is seen as such
        Address from;
        const int size = impl.link.receive_from(from, wire, sizeof wire);
        if (size <= 0) break;
        impl.handle(from, wire, static_cast<std::size_t>(size), impl.clock.now_us());
    }
    impl.timers(impl.clock.now_us());
}

unsigned RoomServer::idle_ms() const noexcept {
    const Impl& impl = *impl_;
    if (impl.next_timer_us == never) return 1000;
    const std::uint64_t now = impl.clock.now_us();
    if (now >= impl.next_timer_us) return 0;
    const std::uint64_t ms = (impl.next_timer_us - now + 999) / 1000;
    return ms > 1000 ? 1000u : static_cast<unsigned>(ms);
}

RoomServerCounters RoomServer::counters() const noexcept { return impl_->counters; }

void RoomServer::on_event(std::function<void(const RoomEvent&)> sink) { impl_->sink = std::move(sink); }

} // namespace sk2::net
