// Rooms on a relay server (include/sk2_net_room.hpp) on simulated links: a RoomServer, games with RoomLinks and raw
// senders on an in-memory network that is keyed by address and has a settable clock, per-pair cuts, loss, duplicates and
// delay. Everything the server sends passes one place (ServerLink below) that holds it to the rule of an open port for the
// whole run: at most one datagram out per datagram in, never larger than it, and to another address than the sender's only
// as an envelope of the same size.
#include "room_wire.hpp"
#include "sk2_net.hpp"
#include "sk2_net_relay.hpp"
#include "sk2_net_room.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

// ---- allocations inside the server, counted while a test asks for it ----------------------------------------------------------
namespace {
long watched_allocations = 0;
int watch_depth = 0; // > 0: the server is working on a datagram and a test wants to know whether it allocates
void* counted_allocation(std::size_t size) {
    if (watch_depth > 0) ++watched_allocations;
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) throw std::bad_alloc();
    return memory;
}
} // namespace
void* operator new(std::size_t size) { return counted_allocation(size); }
void* operator new[](std::size_t size) { return counted_allocation(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { // RoomLink allocates so; all forms must pair with free()
    if (watch_depth > 0) ++watched_allocations;
    return std::malloc(size == 0 ? 1 : size);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    if (watch_depth > 0) ++watched_allocations;
    return std::malloc(size == 0 ? 1 : size);
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {
using namespace sk2::net;
using namespace sk2::net::room_wire;
using Bytes = std::vector<std::uint8_t>;

const char* group = "start";
[[noreturn]] void fail(const std::string& message) {
    std::printf("room tests FAILED [%s]: %s\n", group, message.c_str());
    std::fflush(stdout);
    std::exit(1);
}
void check(bool condition, const std::string& message) {
    if (!condition) fail(message);
}
std::string number(std::uint64_t value) { return std::to_string(value); }

Address at(unsigned a, unsigned b, unsigned c, unsigned d, unsigned port) {
    Address address;
    address.host = (a << 24) | (b << 16) | (c << 8) | d;
    address.port = static_cast<std::uint16_t>(port);
    return address;
}
std::uint64_t key(const Address& address) { return (static_cast<std::uint64_t>(address.host) << 16) | address.port; }
const Address server_address = at(203, 0, 113, 1, 7480);

// ---- the network --------------------------------------------------------------------------------------------------------------
struct Packet {
    Address from;
    Bytes bytes;
};
class Net {
public:
    std::uint64_t now = 5'000'000;
    unsigned loss_percent = 0, duplicate_percent = 0;
    std::uint64_t delay_us = 0;
    std::function<bool(const Address&, const Address&, const Bytes&)> drop; // true: this datagram is lost; also a way to look at traffic
    std::uint64_t sent = 0, to_nowhere = 0;

    void listen(const Address& address) { inbox_[key(address)]; }
    void cut(const Address& a, const Address& b, bool on) { // both directions
        if (on) { cut_.insert({key(a), key(b)}); cut_.insert({key(b), key(a)}); }
        else { cut_.erase({key(a), key(b)}); cut_.erase({key(b), key(a)}); }
    }
    void send(const Address& from, const Address& to, const std::uint8_t* data, std::size_t size) {
        ++sent;
        if (cut_.count({key(from), key(to)}) != 0) return;
        Packet packet{from, Bytes(data, data + size)};
        if (drop && drop(from, to, packet.bytes)) return;
        if (loss_percent != 0 && random() % 100 < loss_percent) return;
        const unsigned copies = duplicate_percent != 0 && random() % 100 < duplicate_percent ? 2 : 1;
        for (unsigned copy = 0; copy < copies; ++copy) {
            if (delay_us == 0) deliver(to, packet);
            else flight_.push_back({now + delay_us, to, packet});
        }
    }
    bool take(const Address& to, Packet& out) {
        const auto found = inbox_.find(key(to));
        if (found == inbox_.end() || found->second.empty()) return false;
        out = std::move(found->second.front());
        found->second.pop_front();
        return true;
    }
    std::size_t waiting(const Address& to) const {
        const auto found = inbox_.find(key(to));
        return found == inbox_.end() ? 0 : found->second.size();
    }
    void advance(std::uint64_t us) {
        now += us;
        while (!flight_.empty() && flight_.front().due <= now) {
            deliver(flight_.front().to, flight_.front().packet);
            flight_.pop_front();
        }
    }

private:
    struct Flight {
        std::uint64_t due;
        Address to;
        Packet packet;
    };
    void deliver(const Address& to, const Packet& packet) {
        const auto found = inbox_.find(key(to));
        if (found == inbox_.end()) { ++to_nowhere; return; } // a forged source: nobody is there
        found->second.push_back(packet);
    }
    std::uint32_t random() {
        seed_ ^= seed_ << 13;
        seed_ ^= seed_ >> 17;
        seed_ ^= seed_ << 5;
        return seed_;
    }
    std::uint32_t seed_ = 0x2545F491u;
    std::map<std::uint64_t, std::deque<Packet>> inbox_;
    std::set<std::pair<std::uint64_t, std::uint64_t>> cut_;
    std::deque<Flight> flight_; // one delay for all: in order of sending
};

class NetClock final : public Clock {
public:
    NetClock(const Net& net, std::uint64_t offset) : net_(net), offset_(offset) {}
    std::uint64_t now_us() noexcept override { return net_.now + offset_; }

private:
    const Net& net_;
    std::uint64_t offset_;
};

// A socket of the simulated network. It carries what UdpLink carries: up to max_wire bytes.
class SimLink final : public AddressLink {
public:
    SimLink(Net& net, const Address& self) : self(self), net_(net) { net_.listen(self); }
    Address self; // may be changed: the router gave this game a new mapping
    bool send_to(const Address& to, const std::uint8_t* data, std::size_t size) noexcept override {
        if (size == 0 || size > max_wire) return false;
        net_.send(self, to, data, size);
        return true;
    }
    int receive_from(Address& from, std::uint8_t* buffer, std::size_t capacity) noexcept override {
        Packet packet;
        if (!net_.take(self, packet)) return 0;
        from = packet.from;
        const std::size_t size = std::min(capacity, packet.bytes.size()); // cut off, as a socket does
        std::copy_n(packet.bytes.begin(), size, buffer);
        return static_cast<int>(size);
    }

private:
    Net& net_;
};

// The server's socket, and the judge of what the server sends (see the top of the file).
std::uint64_t all_server_in = 0, all_server_out = 0, all_server_out_bytes = 0, all_server_in_bytes = 0;
class ServerLink final : public AddressLink {
public:
    explicit ServerLink(Net& net) : net_(net) { net_.listen(server_address); }
    bool send_to(const Address& to, const std::uint8_t* data, std::size_t size) noexcept override {
        const int depth = watch_depth;
        watch_depth = 0; // the network's own bookkeeping is not the server's
        if (!caused_) fail("the server sent a datagram that no datagram caused (" + number(size) + " bytes)");
        if (answered_) fail("the server sent two datagrams for one received");
        if (size > cause_size_) fail("the server sent " + number(size) + " bytes for " + number(cause_size_) + " received");
        if (!(to == cause_from_) && (size != cause_size_ || size <= header_size || data[5] != type_forward))
            fail("the server sent something that is no envelope to another address than the sender's");
        answered_ = true;
        ++all_server_out;
        all_server_out_bytes += size;
        net_.send(server_address, to, data, size);
        watch_depth = depth;
        return true;
    }
    int receive_from(Address& from, std::uint8_t* buffer, std::size_t capacity) noexcept override {
        const int depth = watch_depth;
        watch_depth = 0;
        Packet packet;
        caused_ = net_.take(server_address, packet);
        answered_ = false;
        int result = 0;
        if (caused_) {
            from = cause_from_ = packet.from;
            cause_size_ = packet.bytes.size();
            ++all_server_in;
            all_server_in_bytes += cause_size_;
            const std::size_t size = std::min(capacity, packet.bytes.size());
            std::copy_n(packet.bytes.begin(), size, buffer);
            result = static_cast<int>(size);
        }
        watch_depth = depth;
        return result;
    }

private:
    Net& net_;
    bool caused_ = false, answered_ = false;
    Address cause_from_;
    std::size_t cause_size_ = 0;
};

struct Game;
struct World {
    explicit World(const RoomServerConfig& config = RoomServerConfig()) : link(net), clock(net, 0), server(config, link, clock) {
        server.on_event([this](const RoomEvent& event) { events.push_back(event); });
    }
    Net net;
    ServerLink link;
    NetClock clock;
    RoomServer server;
    std::vector<RoomEvent> events;
    std::vector<Game*> games;
    bool watch = false; // count the server's allocations

    void poll_server() {
        if (watch) ++watch_depth;
        server.poll();
        if (watch) --watch_depth;
    }
    void step(std::uint64_t us = 1000);
    void run(std::uint64_t us) {
        for (std::uint64_t done = 0; done < us; done += 1000) step();
    }
    bool run_until(const std::function<bool()>& reached, std::uint64_t limit_us) {
        for (std::uint64_t done = 0; done < limit_us; done += 1000) {
            if (reached()) return true;
            step();
        }
        return reached();
    }
    unsigned count_events(const std::string& kind, const std::string& text_part = "") const {
        unsigned count = 0;
        for (const RoomEvent& event : events)
            if (kind == event.kind && event.text.find(text_part) != std::string::npos) ++count;
        return count;
    }
    // Every refused datagram is counted under exactly one cause.
    void check_sum() const {
        const RoomServerCounters c = server.counters();
        check(c.refused == c.foreign + c.wrong_version + c.bad_cookie + c.wrong_code + c.not_member + c.bad_target + c.turned_away + c.limited,
              "the server's `refused` is not the sum of its causes");
    }
};

struct Game {
    Game(World& world, const Address& address, std::uint32_t nonce, std::uint64_t give_up_us = 0, const Address& server = server_address)
        : world(world), address(address), link(world.net, address), clock(world.net, 777'777ull * (nonce % 97)), room(config_of(nonce, give_up_us, server), link, clock) {
        world.games.push_back(this);
    }
    ~Game() { world.games.erase(std::find(world.games.begin(), world.games.end(), this)); }
    static RoomLinkConfig config_of(std::uint32_t nonce, std::uint64_t give_up_us, const Address& server) {
        RoomLinkConfig config;
        config.server = server;
        config.nonce = nonce;
        config.give_up_us = give_up_us;
        return config;
    }
    void poll() {
        if (paused) return;
        room.poll();
        for (;;) {
            std::uint8_t buffer[max_wire + 1];
            Address from;
            const int size = room.receive_from(from, buffer, sizeof buffer);
            if (size <= 0) break;
            got.push_back({from, Bytes(buffer, buffer + size)});
        }
    }
    bool inside() const { return room.status().phase == RoomPhase::inside; }
    World& world;
    Address address;
    SimLink link;
    NetClock clock;
    RoomLink room;
    std::vector<Packet> got; // what the lobby would have been handed
    bool paused = false;     // the program hangs: it neither sends nor receives
};
void World::step(std::uint64_t us) {
    net.advance(us);
    poll_server();
    for (Game* game : games) game->poll();
}

using Games = std::vector<std::unique_ptr<Game>>;
Address game_address(unsigned k) { return at(10, 0, k + 1, 1, 5000 + k); }

// `count` games in one room: the first creates it, the others join by its code. Every table is checked against the truth.
void check_tables(World& world, const Games& games, const std::string& what) {
    unsigned inside = 0;
    for (const auto& game : games)
        if (game->inside()) ++inside;
    const RoomStatus first = games[0]->room.status();
    for (const auto& game : games) {
        if (!game->inside()) continue;
        const RoomStatus status = game->room.status();
        check(status.table == first.table && status.code == first.code, what + ": two members hold different tables or codes");
        check(status.table.present[status.slot] && status.table.address[status.slot] == game->link.self && status.self == game->link.self,
              what + ": a member's own entry is not the address it sends from");
        unsigned present = 0;
        for (unsigned slot = 0; slot < room_slots; ++slot) present += status.table.present[slot] ? 1 : 0;
        check(present == inside, what + ": the table has " + number(present) + " members, the room " + number(inside));
    }
    (void)world;
}
Games enter(World& world, unsigned count, unsigned first_address = 0) {
    Games games;
    games.push_back(std::make_unique<Game>(world, game_address(first_address), 0x1000 + first_address));
    games[0]->room.create();
    check(world.run_until([&] { return games[0]->inside(); }, 2'000'000), "the creator did not get its room");
    const std::string code = games[0]->room.status().code;
    for (unsigned k = 1; k < count; ++k) {
        games.push_back(std::make_unique<Game>(world, game_address(first_address + k), 0x1000 + first_address + k));
        games[k]->room.join(code);
        check(world.run_until([&] { return games[k]->inside(); }, 2'000'000), "game " + number(k) + " did not get into the room");
        check(games[k]->room.status().slot == k, "a joiner did not get the lowest free slot");
    }
    world.run(600'000); // everybody's next STATE
    check_tables(world, games, "after entering");
    return games;
}

Bytes message(std::uint8_t type, std::uint8_t a, std::uint8_t b, std::uint32_t token, std::size_t size) {
    Bytes bytes(std::max(size, header_size), 0);
    write_header(bytes.data(), type, a, b, token);
    bytes.resize(size);
    return bytes;
}
Bytes hello_of(std::uint8_t want, std::uint32_t nonce, const std::string& code) {
    Bytes bytes = message(type_hello, want, 0, nonce, room_hello_size);
    std::copy(code.begin(), code.end(), bytes.begin() + header_size);
    return bytes;
}
Bytes enter_of(std::uint8_t want, std::uint32_t nonce, std::uint32_t cookie, const std::string& code) {
    Bytes bytes = message(type_enter, want, 0, nonce, room_hello_size);
    put32(bytes.data() + header_size, cookie);
    std::copy(code.begin(), code.end(), bytes.begin() + header_size + 4);
    return bytes;
}
Bytes forward_of(unsigned from_slot, unsigned to_slot, std::uint32_t token, std::size_t content, std::uint8_t fill = 0x5A) {
    Bytes bytes = message(type_forward, static_cast<std::uint8_t>(from_slot), static_cast<std::uint8_t>(to_slot), token, header_size + content);
    std::fill(bytes.begin() + header_size, bytes.end(), fill);
    return bytes;
}

// Somebody who writes datagrams by hand.
struct Raw {
    Raw(World& world, const Address& address) : world(world), address(address) { world.net.listen(address); }
    World& world;
    Address address;
    void send(const Bytes& bytes) {
        world.net.send(address, server_address, bytes.data(), bytes.size());
        world.poll_server();
    }
    bool reply(Bytes& out) {
        Packet packet;
        if (!world.net.take(address, packet)) return false;
        check(packet.from == server_address, "a raw sender got a datagram from somebody else than the server");
        out = packet.bytes;
        return true;
    }
    void no_reply(const std::string& what) {
        Bytes bytes;
        check(!reply(bytes), what + ": the server answered");
    }
    Header reply_header(const std::string& what, std::size_t size, std::uint8_t type) {
        Bytes bytes;
        check(reply(bytes), what + ": no answer");
        Header header;
        check(bytes.size() == size && read_header(bytes.data(), bytes.size(), header) && header.type == type && header.version == room_version,
              what + ": the answer is not the " + number(size) + "-byte message expected (" + number(bytes.size()) + " bytes)");
        last = bytes;
        return header;
    }
    void refused_with(const std::string& what, RoomReason reason, std::uint32_t token) {
        const Header header = reply_header(what, header_size, type_refuse);
        check(header.a == static_cast<std::uint8_t>(reason) && header.b == room_version && header.token == token, what + ": REFUSE with another reason, version or token");
    }
    std::uint32_t cookie(std::uint8_t want, std::uint32_t nonce, const std::string& code) {
        send(hello_of(want, nonce, code));
        const Header header = reply_header("HELLO", room_challenge_size, type_challenge);
        check(header.token == nonce && header.a == 0 && header.b == 0, "CHALLENGE does not carry the nonce");
        return get32(last.data() + header_size);
    }
    Bytes last;
};

// One datagram that the server must refuse under exactly `cause`, without passing anything on.
void refused(World& world, const std::string& what, std::uint64_t RoomServerCounters::*cause, const std::function<void()>& action) {
    const RoomServerCounters before = world.server.counters();
    action();
    world.poll_server();
    const RoomServerCounters after = world.server.counters();
    check(after.*cause == before.*cause + 1, what + ": not counted under its cause");
    check(after.refused == before.refused + 1, what + ": `refused` moved by " + number(after.refused - before.refused));
    check(after.forwarded == before.forwarded && after.forwarded_bytes == before.forwarded_bytes, what + ": something was forwarded");
    check(after.rooms == before.rooms && after.members == before.members && after.members_moved == before.members_moved, what + ": rooms or members changed");
    world.check_sum();
}

std::string code_of_alphabet(char c) { return std::string(room_code_size, c); }

// ---- codes and texts ----------------------------------------------------------------------------------------------------------
void codes() {
    group = "codes";
    std::string code, shown;
    check(parse_room_code("k7q2-m9xd", code, &shown) && code == "K7Q2M9XD" && shown == "K7Q2-M9XD", "a lower-case code with a dash is not read");
    check(parse_room_code("  K7Q2 M9XD\r\n", code) && code == "K7Q2M9XD", "blanks and line ends count");
    check(parse_room_code("K7\tQ2M9-X-D", code, &shown) && shown == "K7Q2-M9XD", "tabs and dashes count");
    code = "unchanged";
    check(!parse_room_code("K7Q2-M9X", code, &shown) && shown == "K7Q2-M9X" && code == "unchanged", "seven characters pass");
    check(!parse_room_code("K7Q2-M9XDD", code), "nine characters pass");
    check(!parse_room_code("K7Q2-M9XO", code, &shown) && shown == "K7Q2-M9XO", "a letter outside the alphabet passes"); // O looks like 0
    check(!parse_room_code("K7Q2-M9X1", code) && !parse_room_code("K7Q2-M9XI", code) && !parse_room_code("K7Q2-M9XL", code) && !parse_room_code("K7Q2-M9XU", code) &&
              !parse_room_code("K7Q2-M9X0", code),
          "1, I, L, U or 0 pass");
    check(!parse_room_code("", code, &shown) && shown.empty() && parse_room_code("k7", code, &shown) == false && shown == "K7", "a beginning is not tidied up");
    check(show_room_code("K7Q2M9XD") == "K7Q2-M9XD" && show_room_code("K7") == "K7", "show_room_code");
    check(std::strlen(room_code_alphabet) == 30, "the alphabet has not 30 characters");
    for (const RoomReason reason : {RoomReason::version, RoomReason::no_room, RoomReason::full, RoomReason::started, RoomReason::server_full, RoomReason::busy,
                                    RoomReason::closed, RoomReason::no_answer, RoomReason::lost, RoomReason::left})
        check(room_reason_text(reason)[0] != '\0', "a reason has no text");
    check(room_reason_text(RoomReason::none)[0] == '\0' && std::string(room_reason_text(RoomReason::no_room)) == "there is no room with that code", "reason texts");
    std::printf("codes: typed codes are tidied up (case, blanks, dash), 8 characters of 30, every reason has a text\n");
}

// ---- enter ----------------------------------------------------------------------------------------------------------------------
void entering() {
    group = "enter";
    std::set<std::string> seen_codes;
    for (unsigned count = 2; count <= 4; ++count) {
        World world;
        Games games = enter(world, count);
        const RoomStatus status = games[0]->room.status();
        check(status.code.size() == room_code_size && valid_code(reinterpret_cast<const std::uint8_t*>(status.code.data())), "the code is not 8 characters of the alphabet");
        for (unsigned k = 0; k < count; ++k) {
            const RoomStatus mine = games[k]->room.status();
            check(mine.slot == k && mine.table.address[k] == game_address(k) && mine.reason == RoomReason::none && !mine.locked, "slot, address or reason is wrong");
            check(mine.server_ping_ms == 1 && games[k]->room.token() != 0, "no echo measured on a link without delay, or no token");
            for (unsigned other = 0; other < k; ++other) check(games[k]->room.token() != games[other]->room.token(), "two members have one token");
        }
        const RoomServerCounters counters = world.server.counters();
        check(counters.rooms == 1 && counters.members == count && counters.rooms_opened == 1 && counters.members_joined == count && counters.refused == 0,
              "the server counts other rooms or members than there are");
        check(world.count_events("room opened", "by 10.0.1.1:5000") == 1 && world.count_events("player joined", "from 10.0.") == count - 1 && world.events.size() == count,
              "the events of entering are not one per room and joiner");
        seen_codes.insert(status.code);
    }
    {
        // Twenty rooms on one server: twenty different codes, and a test code for the first when one is set.
        RoomServerConfig config;
        config.test_code = "K7Q2M9XD";
        World world(config);
        Games hosts;
        std::set<std::string> codes_here;
        for (unsigned k = 0; k < 20; ++k) {
            hosts.push_back(std::make_unique<Game>(world, at(10, 1, k, 1, 5000), 0x2000 + k));
            hosts[k]->room.create();
            check(world.run_until([&] { return hosts[k]->inside(); }, 2'000'000), "room " + number(k) + " was not opened");
            codes_here.insert(hosts[k]->room.status().code);
            check(hosts[k]->room.status().slot == 0, "a creator is not slot 0");
        }
        check(codes_here.size() == 20 && hosts[0]->room.status().code == "K7Q2M9XD" && world.server.counters().rooms == 20, "codes repeat, or the test code was not used");
        check(hosts[1]->room.status().code != "K7Q2M9XD", "the test code was used twice");
    }
    {
        // An ENTER that arrives again (its WELCOME was lost) gets the same WELCOME and makes nothing new.
        World world;
        Raw raw(world, at(10, 9, 9, 9, 4000));
        const std::uint32_t cookie = raw.cookie(want_create, 77, "");
        raw.send(enter_of(want_create, 77, cookie, ""));
        const Header first = raw.reply_header("ENTER", room_welcome_size, type_welcome);
        const Bytes welcome = raw.last;
        check(first.a == 0 && first.b == 0 && first.token != 0, "WELCOME of a creator: slot, flags or token");
        check(read_address(welcome.data() + header_size + room_code_size) == raw.address, "WELCOME does not say the address the server sees");
        for (unsigned again = 0; again < 3; ++again) {
            raw.send(enter_of(want_create, 77, cookie, ""));
            raw.reply_header("ENTER again", room_welcome_size, type_welcome);
            check(raw.last == welcome, "a repeated ENTER got another WELCOME");
        }
        const RoomServerCounters counters = world.server.counters();
        check(counters.rooms == 1 && counters.rooms_opened == 1 && counters.members == 1 && counters.members_joined == 1, "a repeated ENTER made a room or a member");
        // The same address with another nonce (the game was started again): the old membership ends, a new room opens.
        const std::uint32_t cookie2 = raw.cookie(want_create, 78, "");
        raw.send(enter_of(want_create, 78, cookie2, ""));
        const Header second = raw.reply_header("ENTER of a new run", room_welcome_size, type_welcome);
        check(second.token != first.token && world.server.counters().rooms == 1 && world.server.counters().rooms_closed == 1 && world.count_events("room closed", "entered again") == 1,
              "a second run from the same address did not replace the first");
    }
    for (const std::uint8_t lost : {type_hello, type_challenge, type_enter, type_welcome}) {
        World world;
        Games games = enter(world, 1);
        unsigned dropped = 0;
        world.net.drop = [&](const Address&, const Address&, const Bytes& bytes) {
            if (bytes.size() < header_size || bytes[5] != lost || dropped == 2) return false;
            ++dropped;
            return true;
        };
        Game joiner(world, game_address(1), 0x1001);
        joiner.room.join(games[0]->room.status().code);
        check(world.run_until([&] { return joiner.inside(); }, 3'000'000), "a lost message of type " + number(lost) + " was not made up for");
        check(dropped == 2 && joiner.room.status().requests_sent >= 4 && world.server.counters().members == 2 && world.server.counters().members_joined == 2,
              "losing type " + number(lost) + ": drops, requests or members are not as expected");
    }
    {
        // The round trip to the server, measured by the echo in STATE: 20 ms each way.
        World world;
        world.net.delay_us = 20'000;
        Games games = enter(world, 2);
        world.run(3'000'000);
        for (const auto& game : games) {
            const unsigned ping = game->room.status().server_ping_ms;
            check(ping >= 40 && ping <= 43, "the round trip over 2 x 20 ms is shown as " + number(ping) + " ms");
        }
        check(world.server.idle_ms() > 0 && world.server.idle_ms() <= 1000, "idle_ms with a room");
        World empty;
        check(empty.server.idle_ms() == 1000, "idle_ms without a room");
    }
    std::printf("enter: rooms of 2, 3 and 4 with equal tables; 20 rooms with 20 codes; a repeated ENTER gets the same WELCOME; lost HELLO, CHALLENGE, ENTER, WELCOME (2 each) made up for; ping 40 ms over 2 x 20 ms\n");
}

// ---- forward --------------------------------------------------------------------------------------------------------------------
Bytes payload_of(unsigned from, unsigned to, std::size_t size) {
    Bytes bytes(size);
    for (std::size_t index = 0; index < size; ++index) bytes[index] = static_cast<std::uint8_t>(from * 64 + to * 16 + index * 7 + 3);
    if (size < 6) return bytes;
    bytes[0] = 'S'; bytes[1] = 'K'; bytes[2] = '2'; bytes[3] = 'L'; // like the lobby's, but no probe
    bytes[4] = 3;
    bytes[5] = 1;
    return bytes;
}
void forwarding() {
    group = "forward";
    unsigned pairs = 0;
    for (unsigned count = 2; count <= 4; ++count) {
        World world;
        Games games = enter(world, count);
        const RoomServerCounters before = world.server.counters();
        world.watch = true;
        watched_allocations = 0;
        std::uint64_t bytes = 0;
        for (unsigned from = 0; from < count; ++from)
            for (unsigned to = 0; to < count; ++to) {
                if (from == to) continue;
                const Bytes payload = payload_of(from, to, 20 + from * 100 + to * 10);
                check(games[from]->room.send_to(game_address(to), payload.data(), payload.size()), "send_to a member's address failed");
                bytes += payload.size() + header_size;
                ++pairs;
            }
        world.step();
        world.watch = false;
        check(watched_allocations == 0, "the server allocated while forwarding (" + number(static_cast<std::uint64_t>(watched_allocations)) + " times)");
        const RoomServerCounters after = world.server.counters();
        check(after.forwarded - before.forwarded == count * (count - 1) && after.forwarded_bytes - before.forwarded_bytes == bytes && after.refused == 0,
              "the server did not forward every payload once");
        for (unsigned to = 0; to < count; ++to) {
            check(games[to]->got.size() == count - 1, "a member got " + number(games[to]->got.size()) + " payloads instead of " + number(count - 1));
            std::set<unsigned> senders;
            for (const Packet& packet : games[to]->got) {
                unsigned from = 0;
                while (from < count && !(game_address(from) == packet.from)) ++from;
                check(from < count && from != to && senders.insert(from).second, "a payload is attributed to no member, to the receiver, or twice to one");
                check(packet.bytes == payload_of(from, to, 20 + from * 100 + to * 10), "a payload arrived changed");
            }
            check(games[to]->room.status().forwarded_in == count - 1 && games[to]->room.status().forwarded_out == count - 1 && games[to]->room.status().refused == 0,
                  "RoomLink's counters after forwarding");
            games[to]->got.clear();
        }
    }
    {
        World world;
        Games games = enter(world, 3);
        // The lobby's probes go straight, from the same socket, and the server sees nothing of them.
        for (const std::uint8_t type : {std::uint8_t{6}, std::uint8_t{7}}) {
            Bytes probe = payload_of(0, 1, 28);
            probe[5] = type;
            const RoomServerCounters before = world.server.counters();
            check(games[0]->room.send_to(game_address(1), probe.data(), probe.size()), "a probe was not sent");
            world.step();
            const RoomServerCounters after = world.server.counters();
            check(after.forwarded == before.forwarded && after.refused == before.refused, "a probe passed through the server");
            check(games[1]->got.size() == 1 && games[1]->got[0].bytes == probe && games[1]->got[0].from == game_address(0), "a probe did not arrive straight and unchanged");
            games[1]->got.clear();
        }
        check(games[0]->room.status().direct_out == 2 && games[1]->room.status().direct_in == 2, "probes are not counted as direct");
        // A probe may go to an address that is no member's (the lobby decides); everything else may not.
        const Bytes probe = [&] { Bytes b = payload_of(0, 1, 28); b[5] = 6; return b; }();
        check(games[0]->room.send_to(at(10, 7, 7, 7, 7), probe.data(), probe.size()), "a probe to another address was refused");
        const Bytes small_one = payload_of(0, 1, 1), large = payload_of(0, 1, max_datagram), too_large = payload_of(0, 1, max_datagram + 1);
        check(!games[0]->room.send_to(at(10, 7, 7, 7, 7), large.data(), large.size()), "a lobby datagram was sent to an address that is no member's");
        check(!games[0]->room.send_to(game_address(0), large.data(), large.size()), "a lobby datagram was sent to the own address");
        check(!games[0]->room.send_to(game_address(1), too_large.data(), too_large.size()), "1201 bytes were taken");
        check(!games[0]->room.send_to(game_address(1), large.data(), 0), "0 bytes were taken");
        check(games[0]->room.send_to(game_address(1), large.data(), large.size()) && games[0]->room.send_to(game_address(2), small_one.data(), small_one.size()), "1200 bytes or 1 byte were not taken");
        world.step();
        check(games[1]->got.size() == 1 && games[1]->got[0].bytes == large && games[2]->got.size() == 1 && games[2]->got[0].bytes == small_one, "1200 bytes or 1 byte did not arrive");
        check(world.server.counters().forwarded == 2 && world.server.counters().forwarded_bytes == max_wire + header_size + 1, "the server's count of the largest and the smallest envelope");
        // Before it is inside, a RoomLink carries nothing for the lobby.
        Game outsider(world, at(10, 8, 8, 8, 8), 0x8888);
        check(!outsider.room.send_to(game_address(1), large.data(), large.size()) && outsider.room.token() == 0, "a RoomLink that is in no room sent a lobby datagram");
    }
    std::printf("forward: %u payloads between all pairs of rooms of 2, 3 and 4 arrive once, unchanged, from the sender's table address; no allocation in the server; probes go straight; 1 and 1200 bytes pass, 0 and 1201 are refused locally\n", pairs);
}

// ---- refusals -------------------------------------------------------------------------------------------------------------------
void refusals() {
    group = "refusals";
    unsigned cases = 0;
    World world;
    Games games = enter(world, 3);            // room 0: slots 0, 1, 2
    Games other = enter(world, 1, 10);        // room 1: slot 0 only
    for (auto& game : games) game->paused = true; // the games stand still: only the datagrams written here travel
    for (auto& game : other) game->paused = true;
    const std::string code = games[0]->room.status().code;
    const std::uint32_t token0 = games[0]->room.token(), token1 = games[1]->room.token(), token2 = games[2]->room.token();
    Raw member0(world, game_address(0)), member1(world, game_address(1)), member2(world, game_address(2)), lonely(world, game_address(10));
    Raw stranger(world, at(192, 0, 2, 9, 999));
    const auto foreign = &RoomServerCounters::foreign;
    const auto not_member = &RoomServerCounters::not_member;
    const auto bad_target = &RoomServerCounters::bad_target;
    unsigned port = 20000;
    // Each case from its own address, so that the limit on refusals per address never decides what is answered.
    const auto fresh = [&] { return std::make_unique<Raw>(world, at(192, 0, (port >> 8) & 0xFF, port & 0xFF, port)); };
    const auto silent = [&](const std::string& what, std::uint64_t RoomServerCounters::*cause, Bytes bytes) {
        ++port;
        auto raw = fresh();
        refused(world, what, cause, [&] { raw->send(bytes); });
        raw->no_reply(what);
        ++cases;
    };

    // Not this protocol, or malformed.
    { Bytes bytes = hello_of(want_create, 5, ""); bytes[3] = 'X'; silent("wrong magic", foreign, bytes); }
    silent("an empty-looking datagram of 5 bytes", foreign, Bytes(5, 'S'));
    silent("a header cut at 11 bytes", foreign, message(type_hello, want_create, 0, 5, 11));
    silent("HELLO of 63 bytes", foreign, message(type_hello, want_create, 0, 5, 63));
    silent("HELLO of 65 bytes", foreign, message(type_hello, want_create, 0, 5, 65));
    silent("HELLO of 12 bytes", foreign, message(type_hello, want_create, 0, 5, 12));
    silent("ENTER of 63 bytes", foreign, message(type_enter, want_create, 0, 5, 63));
    silent("ENTER of 65 bytes", foreign, message(type_enter, want_create, 0, 5, 65));
    silent("HELLO with want 0", foreign, message(type_hello, 0, 0, 5, 64));
    silent("HELLO with want 3", foreign, message(type_hello, 3, 0, 5, 64));
    silent("HELLO with nonce 0", foreign, message(type_hello, want_create, 0, 0, 64));
    silent("HELLO with b set", foreign, message(type_hello, want_create, 1, 5, 64));
    silent("HELLO to create with a code", foreign, hello_of(want_create, 5, code));
    silent("HELLO to join without a code", foreign, hello_of(want_join, 5, ""));
    silent("HELLO to join with a lower-case code", foreign, hello_of(want_join, 5, "k7q2m9xd"));
    for (const std::size_t where : {std::size_t{20}, std::size_t{41}, std::size_t{63}}) {
        Bytes bytes = hello_of(want_join, 5, code);
        bytes[where] = 1;
        silent("HELLO with padding that is not zero at " + number(where), foreign, bytes);
    }
    for (const std::size_t where : {std::size_t{24}, std::size_t{63}}) {
        Bytes bytes = enter_of(want_join, 5, 0, code);
        bytes[where] = 0x80;
        silent("ENTER with padding that is not zero at " + number(where), foreign, bytes);
    }
    silent("ENTER to create with a code", foreign, enter_of(want_create, 5, 0, code));
    silent("KEEP of 43 bytes", foreign, message(type_keep, 0, 0, token0, 43));
    silent("KEEP of 45 bytes", foreign, message(type_keep, 0, 0, token0, 45));
    silent("KEEP with flag bit 1", foreign, message(type_keep, 0, 2, token0, 44));
    silent("KEEP from slot 4", foreign, message(type_keep, 4, 0, token0, 44));
    for (const std::size_t where : {std::size_t{16}, std::size_t{43}}) {
        Bytes bytes = message(type_keep, 0, 0, token0, 44);
        bytes[where] = 7;
        silent("KEEP with padding that is not zero at " + number(where), foreign, bytes);
    }
    silent("LEAVE of 13 bytes", foreign, message(type_leave, 0, 0, token0, 13));
    silent("LEAVE with b set", foreign, message(type_leave, 0, 1, token0, 12));
    silent("FWD of 12 bytes (no content)", foreign, message(type_forward, 0, 1, token0, 12));
    for (const unsigned value : {0u, 2u, 4u, 6u, 9u, 10u, 255u}) { // CHALLENGE, WELCOME, STATE and REFUSE are the server's own
        const std::uint8_t type = static_cast<std::uint8_t>(value);
        silent("a message of type " + number(type) + ", which the server never takes", foreign, message(type, 0, 0, token0, type == type_refuse ? 12 : 44));
    }
    silent("1213 bytes", foreign, forward_of(0, 1, token0, max_datagram + 1));
    silent("1400 bytes", foreign, forward_of(0, 1, token0, 1388));
    refused(world, "FWD of 1213 bytes from a member", foreign, [&] { member0.send(forward_of(0, 1, token0, max_datagram + 1)); });
    member0.no_reply("oversized FWD from a member");
    member1.no_reply("oversized FWD from a member, at its target");
    ++cases;

    // Another version: told so in 12 bytes, whatever the rest looks like.
    for (const std::size_t size : {std::size_t{64}, std::size_t{12}, std::size_t{700}}) {
        ++port;
        auto raw = fresh();
        Bytes bytes = message(type_hello, want_create, 0, 0xABCD0000u + static_cast<std::uint32_t>(size), size);
        bytes[4] = 2;
        refused(world, "version 2", &RoomServerCounters::wrong_version, [&] { raw->send(bytes); });
        raw->refused_with("version 2", RoomReason::version, 0xABCD0000u + static_cast<std::uint32_t>(size));
        ++cases;
    }
    {
        // A member's FWD in another version is not passed on either.
        Bytes bytes = forward_of(0, 1, token0, 30);
        bytes[4] = 0;
        refused(world, "FWD of version 0 from a member", &RoomServerCounters::wrong_version, [&] { member0.send(bytes); });
        member0.refused_with("FWD of version 0", RoomReason::version, token0);
        ++cases;
    }

    // Cookies.
    {
        ++port;
        auto raw = fresh();
        const std::uint32_t cookie = raw->cookie(want_join, 31, code);
        for (const std::uint32_t wrong : {cookie ^ 1u, cookie ^ 0x80000000u, 0u, ~cookie}) {
            refused(world, "ENTER with a wrong cookie", &RoomServerCounters::bad_cookie, [&] { raw->send(enter_of(want_join, 31, wrong, code)); });
            raw->reply_header("ENTER with a wrong cookie", room_challenge_size, type_challenge); // a fresh one, 16 bytes for 64
            check(get32(raw->last.data() + header_size) == cookie, "the fresh cookie differs within one time step");
            ++cases;
        }
        // The cookie belongs to its address, port, nonce and wish.
        ++port;
        auto thief = fresh();
        refused(world, "a cookie used from another address", &RoomServerCounters::bad_cookie, [&] { thief->send(enter_of(want_join, 31, cookie, code)); });
        thief->reply_header("a cookie used from another address", room_challenge_size, type_challenge);
        refused(world, "a cookie used with another nonce", &RoomServerCounters::bad_cookie, [&] { raw->send(enter_of(want_join, 32, cookie, code)); });
        refused(world, "a cookie for joining used to create", &RoomServerCounters::bad_cookie, [&] { raw->send(enter_of(want_create, 31, cookie, "")); });
        Bytes drained;
        while (raw->reply(drained)) {}
        cases += 3;
        // Age: good in its 8-second step and the next, stale after that.
        ++port;
        auto late = fresh();
        const std::uint32_t old_cookie = late->cookie(want_join, 41, code_of_alphabet('2'));
        world.net.advance(8'000'000 - world.net.now % 8'000'000 + 7'999'000); // the last millisecond of the next step
        const RoomServerCounters before = world.server.counters();
        late->send(enter_of(want_join, 41, old_cookie, code_of_alphabet('2')));
        late->refused_with("ENTER with a cookie of the step before and a wrong code", RoomReason::no_room, 41);
        check(world.server.counters().bad_cookie == before.bad_cookie && world.server.counters().wrong_code == before.wrong_code + 1, "a cookie of the step before was not taken");
        world.net.advance(1000); // two steps old
        refused(world, "ENTER with a cookie two steps old", &RoomServerCounters::bad_cookie, [&] { late->send(enter_of(want_join, 41, old_cookie, code_of_alphabet('2'))); });
        late->reply_header("ENTER with a stale cookie", room_challenge_size, type_challenge);
        check(get32(late->last.data() + header_size) != old_cookie, "the cookie did not change with the time step");
        ++cases;
        // The games stood still for those seconds: their keep-alives, by hand.
        member0.send(message(type_keep, 0, 0, token0, 44));
        member1.send(message(type_keep, 1, 0, token1, 44));
        member2.send(message(type_keep, 2, 0, token2, 44));
        lonely.send(message(type_keep, 0, 0, other[0]->room.token(), 44));
        Bytes state;
        for (Raw* raw_member : {&member0, &member1, &member2, &lonely}) check(raw_member->reply(state) && state.size() == room_state_size, "KEEP by hand got no STATE");
    }

    // Codes.
    for (const std::string& wrong : {code_of_alphabet('2'), code.substr(0, 7) + (code[7] == 'Z' ? "Y" : "Z"), other[0]->room.status().code.substr(1) + "2"}) {
        ++port;
        auto raw = fresh();
        const std::uint32_t cookie = raw->cookie(want_join, 51, wrong);
        refused(world, "ENTER with a code that no room has", &RoomServerCounters::wrong_code, [&] { raw->send(enter_of(want_join, 51, cookie, wrong)); });
        raw->refused_with("a wrong code", RoomReason::no_room, 51);
        ++cases;
    }

    // FWD from somebody who is not the member it names.
    const auto closed_to = [&](const std::string& what, Raw& raw, const Bytes& bytes) {
        const Header named = [&] { Header h; read_header(bytes.data(), bytes.size(), h); return h; }();
        refused(world, what, not_member, [&] { raw.send(bytes); });
        raw.refused_with(what, RoomReason::closed, named.token);
        member0.no_reply(what);
        member1.no_reply(what);
        member2.no_reply(what);
        ++cases;
    };
    { ++port; auto raw = fresh(); closed_to("FWD from an address that is no member's, without a token", *raw, forward_of(0, 1, 0, 30)); }
    { ++port; auto raw = fresh(); closed_to("FWD from an address that is no member's, with a made-up token", *raw, forward_of(0, 1, 0x12345678, 30)); }
    { ++port; auto raw = fresh(); closed_to("FWD from a new address with a member's token and another slot", *raw, forward_of(2, 1, token0, 30)); }
    { ++port; auto raw = fresh(); closed_to("KEEP from an address that is no member's", *raw, message(type_keep, 0, 0, token0 ^ 0x10, 44)); }
    { ++port; auto raw = fresh(); closed_to("FWD from slot 7", *raw, forward_of(7, 1, token0, 30)); }
    {
        ++port;
        auto raw = fresh();
        { // A LEAVE that names no member (also the repeats of every real one): counted as that, no refusal, no answer.
            const RoomServerCounters before = world.server.counters();
            raw->send(message(type_leave, 0, 0, token0 + 1, 12));
            world.poll_server();
            const RoomServerCounters after = world.server.counters();
            check(after.leaves_late == before.leaves_late + 1 && after.refused == before.refused && after.members == before.members && after.forwarded == before.forwarded,
                  "LEAVE from an address that is no member's: not counted as a late LEAVE only");
        }
        raw->no_reply("LEAVE of no member");
        ++cases;
    }
    // (Each member gets at most 5 refusals a second; time passes between these.)
    world.net.advance(1'000'000);
    { Bytes forged = forward_of(0, 1, token0 ^ 0x01000000u, 30); refused(world, "FWD with a wrong token from the member's address", not_member, [&] { member0.send(forged); }); member0.refused_with("wrong token", RoomReason::closed, token0 ^ 0x01000000u); member1.no_reply("wrong token, target"); ++cases; }
    { refused(world, "FWD with token 0 from the member's address", not_member, [&] { member0.send(forward_of(0, 1, 0, 30)); }); member0.refused_with("token 0", RoomReason::closed, 0); member1.no_reply("token 0, target"); ++cases; }
    { refused(world, "FWD naming another member's slot as sender, own token", not_member, [&] { member0.send(forward_of(2, 1, token0, 30)); }); member0.refused_with("another slot", RoomReason::closed, token0); member1.no_reply("another slot, target"); ++cases; }
    { refused(world, "FWD naming another member's slot and token as sender", not_member, [&] { member0.send(forward_of(2, 1, token2, 30)); }); member0.refused_with("another member's slot and token", RoomReason::closed, token2); member1.no_reply("another member, target"); ++cases; }
    { refused(world, "KEEP with another member's token", not_member, [&] { member1.send(message(type_keep, 1, 0, token0, 44)); }); member1.refused_with("KEEP with another token", RoomReason::closed, token0); ++cases; }
    { refused(world, "FWD from a member of another room with a token of this one", not_member, [&] { lonely.send(forward_of(0, 1, token0, 30)); }); lonely.refused_with("a token of another room", RoomReason::closed, token0); member1.no_reply("token of another room, target"); ++cases; }
    world.net.advance(1'000'000);

    // FWD to a slot that cannot be a target.
    const auto no_target = [&](const std::string& what, Raw& raw, const Bytes& bytes) {
        refused(world, what, bad_target, [&] { raw.send(bytes); });
        for (Raw* each : {&member0, &member1, &member2, &lonely}) each->no_reply(what);
        ++cases;
    };
    no_target("FWD to an empty slot", member0, forward_of(0, 3, token0, 30));
    no_target("FWD to the own slot", member0, forward_of(0, 0, token0, 30));
    no_target("FWD to the own slot (slot 2)", member2, forward_of(2, 2, token2, 30));
    no_target("FWD to slot 9", member0, forward_of(0, 9, token0, 30));
    no_target("FWD to slot 4", member1, forward_of(1, 4, token1, 30));
    no_target("FWD to slot 255", member1, forward_of(1, 255, token1, 30));
    // The other room has slot 0 only; slots 1 and 2 exist in the first room. Nothing crosses.
    no_target("FWD into another room (slot 1)", lonely, forward_of(0, 1, other[0]->room.token(), 30));
    no_target("FWD into another room (slot 2)", lonely, forward_of(0, 2, other[0]->room.token(), 30));

    // What a member received, sent again by a third party: it carries the RECEIVER's token and the sender's slot.
    {
        member0.send(forward_of(0, 1, token0, 50, 0x33));
        Bytes delivered;
        check(member1.reply(delivered) && delivered.size() == header_size + 50, "a good FWD did not arrive");
        Header header;
        read_header(delivered.data(), delivered.size(), header);
        check(header.token == token1 && header.a == 0 && header.b == 1 && delivered[header_size] == 0x33 && delivered[delivered.size() - 1] == 0x33,
              "the envelope did not arrive with the receiver's token and the same content");
        check(token1 != token0, "two tokens are equal");
        ++port;
        auto raw = fresh();
        closed_to("an envelope replayed from a third address", *raw, delivered);
        // ... and by the receiver itself (reflected): its token, but the sender's slot.
        refused(world, "an envelope sent back by its receiver", not_member, [&] { member1.send(delivered); });
        Bytes drained;
        while (member1.reply(drained)) {}
        member0.no_reply("a reflected envelope");
        ++cases;
    }
    const RoomServerCounters counters = world.server.counters();
    check(counters.forwarded == 1 && counters.rooms == 2 && counters.members == 4, "after all refusals the rooms are not as before");

    // What a RoomLink refuses of what comes from the server's address, and what it leaves alone.
    {
        World second;
        Games here = enter(second, 3);
        Game& game = *here[1];
        const std::uint32_t token = game.room.token();
        const auto from_server = [&](const Bytes& bytes) { second.net.send(server_address, game.address, bytes.data(), bytes.size()); };
        const auto link_refuses = [&](const std::string& what, const Bytes& bytes) {
            const std::uint64_t before = game.room.status().refused;
            from_server(bytes);
            game.poll();
            check(game.got.empty(), what + ": the lobby was handed something");
            check(game.room.status().refused == before + 1 && game.inside(), what + ": not counted as refused by the RoomLink, or it left the room");
            ++cases;
        };
        link_refuses("FWD with another token", forward_of(0, 1, token ^ 1, 30));
        link_refuses("FWD with token 0", forward_of(0, 1, 0, 30));
        link_refuses("FWD for another slot", forward_of(0, 2, token, 30));
        link_refuses("FWD from the own slot", forward_of(1, 1, token, 30));
        { // An envelope from a slot the table here does not hold comes from a member that is newer than the table (it joined
          // after the last STATE): not counted as refused, dropped (there is no address to name its sender by), and the table
          // is asked for at once, five times a second at most.
            here[0]->paused = here[2]->paused = true;
            const std::uint64_t at_start = all_server_in;
            check(second.run_until([&] { return all_server_in > at_start; }, 600'000), "the game sends no KEEP");
            second.run(20'000); // the answer is in; the next KEEP of its own is due in about 230 ms
            const RoomStatus before = game.room.status();
            const std::uint64_t in_before = all_server_in;
            from_server(forward_of(3, 1, token, 30));
            second.run(20'000);
            check(game.got.empty(), "FWD from a slot that is not in the table: the lobby was handed something");
            check(game.room.status().refused == before.refused && game.room.status().early == before.early + 1 && game.inside(),
                  "FWD from a slot that is not in the table: not counted as early, or counted as refused");
            check(all_server_in == in_before + 1, "FWD from a slot that is not in the table: the table was not asked for at once");
            from_server(forward_of(3, 1, token, 30));
            second.run(20'000);
            check(game.room.status().early == before.early + 2 && all_server_in == in_before + 1, "a second early envelope within 200 ms asked for the table again");
            here[0]->paused = here[2]->paused = false;
            second.run(300'000);
            game.got.clear();
            ++cases;
        }
        link_refuses("FWD from slot 9", forward_of(9, 1, token, 30));
        link_refuses("FWD without content", message(type_forward, 0, 1, token, 12));
        link_refuses("FWD of 1213 bytes", forward_of(0, 1, token, max_datagram + 1));
        { Bytes bytes = forward_of(0, 1, token, 30); bytes[4] = 2; link_refuses("FWD of version 2", bytes); }
        { Bytes bytes = forward_of(0, 1, token, 30); bytes[0] = 'X'; link_refuses("another magic from the server's address", bytes); }
        // A STATE that is right in everything but the token (it says "locked" and a table without the others).
        const auto state_of = [&](std::uint8_t slot, std::uint32_t with_token) {
            Bytes bytes = message(type_state, slot, flag_locked, with_token, 44);
            RoomTable alone;
            alone.present[1] = true;
            alone.address[1] = game.address;
            write_table(bytes.data() + header_size + 4, alone);
            return bytes;
        };
        link_refuses("STATE with another token", state_of(1, token ^ 1));
        link_refuses("STATE with token 0", state_of(1, 0));
        link_refuses("STATE for another slot", state_of(0, token));
        check(!game.room.status().locked && game.room.status().table.present[0] && game.room.status().table.present[2], "a refused STATE changed the table or the lock");
        link_refuses("STATE without this member in its table", message(type_state, 1, 0, token, 44));
        link_refuses("STATE of 43 bytes", message(type_state, 1, 0, token, 43));
        link_refuses("REFUSE closed with another token", message(type_refuse, 7, room_version, token ^ 1, 12));
        link_refuses("REFUSE with reason 0", message(type_refuse, 0, room_version, token, 12));
        link_refuses("REFUSE with reason 8", message(type_refuse, 8, room_version, token, 12));
        link_refuses("REFUSE full to a member", message(type_refuse, 3, room_version, token, 12));
        link_refuses("REFUSE version naming this version", message(type_refuse, 1, room_version, token, 12));
        link_refuses("CHALLENGE to a member", message(type_challenge, 0, 0, 0x1001, 16));
        link_refuses("WELCOME with another token to a member", message(type_welcome, 1, 0, token ^ 1, 54));
        // A good envelope still passes, and is attributed to the slot's table address.
        from_server(forward_of(2, 1, token, 30, 0x44));
        game.poll();
        check(game.got.size() == 1 && game.got[0].from == game_address(2) && game.got[0].bytes == Bytes(30, 0x44), "a good envelope was not handed to the lobby");
        game.got.clear();
        // The same bytes from another address than the server's are no envelope. From a member's address they are handed on as
        // they came (the lobby, which knows no such datagram, drops them); from anybody else they are not taken at all.
        const Bytes forged = forward_of(2, 1, token, 30, 0x44);
        const std::uint64_t refused_before = game.room.status().refused, direct_before = game.room.status().direct_in;
        second.net.send(game_address(2), game.address, forged.data(), forged.size());
        second.net.send(at(192, 0, 2, 77, 7480), game.address, forged.data(), forged.size());
        game.poll();
        check(game.got.size() == 1 && game.got[0].bytes == forged && game.got[0].from == game_address(2), "an envelope that did not come from the server was opened, or a stranger's datagram was taken");
        check(game.room.status().refused == refused_before + 1 && game.room.status().direct_in == direct_before + 1 && game.room.status().forwarded_in == 1, "counters after envelopes from elsewhere");
        game.got.clear();
        ++cases;
        // Of the lobby's datagrams only the probes travel straight. A JOIN, START or LEAVE straight from a member's address
        // (which anybody can write as the source) or from a stranger never reaches the lobby; a member's probe does.
        for (const std::uint8_t type : {std::uint8_t{1}, std::uint8_t{3}, std::uint8_t{4}}) {
            const Bytes lobby = {'S', 'K', '2', 'L', 1, type, 0, 0, 0, 0, 0, 0};
            second.net.send(game_address(2), game.address, lobby.data(), lobby.size());
            second.net.send(at(192, 0, 2, 78, 7001), game.address, lobby.data(), lobby.size());
        }
        const Bytes probe = {'S', 'K', '2', 'L', 1, 6, 0, 0, 0, 0, 0, 0};
        second.net.send(game_address(2), game.address, probe.data(), probe.size());
        second.net.send(at(192, 0, 2, 78, 7001), game.address, probe.data(), probe.size());
        game.poll();
        check(game.got.size() == 1 && game.got[0].bytes == probe && game.got[0].from == game_address(2), "a lobby datagram that did not come through the server reached the lobby");
        check(game.room.status().refused == refused_before + 8 && game.room.status().direct_in == direct_before + 2, "counters after lobby datagrams from elsewhere");
        game.got.clear();
        ++cases;
        // REFUSE closed with the right token ends the membership.
        from_server(message(type_refuse, 7, room_version, token, 12));
        game.poll();
        check(game.room.status().phase == RoomPhase::closed && game.room.status().reason == RoomReason::closed, "REFUSE closed with the member's token did not close the RoomLink");
    }
    {
        // A server of another version: the game reads its REFUSE and says which version it speaks.
        World second;
        const Address old_server = at(203, 0, 113, 2, 7480);
        second.net.listen(old_server);
        Game game(second, game_address(0), 0x4242, 0, old_server);
        game.room.create();
        second.step();
        Packet hello;
        check(second.net.take(old_server, hello) && hello.bytes.size() == room_hello_size && hello.bytes[5] == type_hello, "no HELLO reached the other server");
        Bytes wrong_token = message(type_refuse, 1, 3, 0x4243, 12);
        wrong_token[4] = 3;
        second.net.send(old_server, game.address, wrong_token.data(), wrong_token.size());
        second.step();
        check(game.room.status().phase == RoomPhase::asking && game.room.status().refused == 1, "a REFUSE with another nonce was taken");
        Bytes refusal = message(type_refuse, 1, 3, 0x4242, 12);
        refusal[4] = 3; // a version-3 server writes its own version into the header too
        second.net.send(old_server, game.address, refusal.data(), refusal.size());
        second.step();
        const RoomStatus status = game.room.status();
        check(status.phase == RoomPhase::closed && status.reason == RoomReason::version && status.server_version == 3, "REFUSE version was not read (reason, server_version)");
        ++cases;
    }
    world.check_sum();
    std::printf("refusals: %u cases, each under its counter (foreign %llu, wrong_version %llu, bad_cookie %llu, wrong_code %llu, not_member %llu, bad_target %llu), nothing forwarded but the 1 good envelope\n",
                cases, static_cast<unsigned long long>(counters.foreign), static_cast<unsigned long long>(counters.wrong_version), static_cast<unsigned long long>(counters.bad_cookie),
                static_cast<unsigned long long>(counters.wrong_code), static_cast<unsigned long long>(counters.not_member), static_cast<unsigned long long>(counters.bad_target));
}

// ---- turned away: full, started, server full; lock ------------------------------------------------------------------------------
void turning_away() {
    group = "full and lock";
    {
        World world;
        Games games = enter(world, 4);
        Game fifth(world, game_address(4), 0x1004);
        fifth.room.join(games[0]->room.status().code);
        check(world.run_until([&] { return fifth.room.status().phase == RoomPhase::closed; }, 2'000'000) && fifth.room.status().reason == RoomReason::full, "a fifth game was not told that the room is full");
        check(world.server.counters().turned_away == 1 && world.server.counters().members == 4 && world.server.counters().refused == 1, "a full room: counters");
        world.check_sum();
    }
    {
        World world;
        Games games = enter(world, 2);
        // A lock flag from another slot than 0 changes nothing.
        Raw member1(world, game_address(1));
        games[1]->paused = true;
        member1.send(message(type_keep, 1, flag_locked, games[1]->room.token(), 44));
        const Header state = member1.reply_header("KEEP with the lock flag from slot 1", room_state_size, type_state);
        check(state.b == 0 && state.a == 1 && state.token == games[1]->room.token(), "a lock flag from slot 1 locked the room");
        games[1]->paused = false;
        games[1]->room.lock(); // a RoomLink that is not slot 0 does not even ask
        world.run(600'000);
        check(!games[0]->room.status().locked && !games[1]->room.status().locked && world.count_events("game started") == 0, "the room is locked without its host");
        Game third(world, game_address(2), 0x1002);
        third.room.join(games[0]->room.status().code);
        check(world.run_until([&] { return third.inside(); }, 2'000'000), "an open room did not take a third game");
        // The host locks: for good.
        games[0]->room.lock();
        world.step();
        check(world.run_until([&] { return games[1]->room.status().locked && third.room.status().locked && games[0]->room.status().locked; }, 600'000), "the members did not learn of the lock");
        world.run(3'000'000); // the host's KEEPs go on carrying the flag: the operator is told once
        check(world.count_events("game started", "with 3 players") == 1 && world.count_events("game started") == 1, "the lock was not reported once, as the start of a game with 3 players");
        Game fourth(world, game_address(3), 0x1003);
        fourth.room.join(games[0]->room.status().code);
        check(world.run_until([&] { return fourth.room.status().phase == RoomPhase::closed; }, 2'000'000) && fourth.room.status().reason == RoomReason::started, "a join into a locked room was not answered with `started`");
        check(world.server.counters().turned_away == 1 && world.server.counters().members == 3, "a locked room: counters");
        // A member that asks again gets its WELCOME with the lock flag.
        Raw member2(world, game_address(2));
        third.paused = true;
        const std::uint32_t cookie = member2.cookie(want_join, 0x1002, games[0]->room.status().code);
        member2.send(enter_of(want_join, 0x1002, cookie, games[0]->room.status().code));
        check(member2.reply_header("ENTER again in a locked room", room_welcome_size, type_welcome).b == flag_locked, "WELCOME of a locked room has no lock flag");
        world.check_sum();
    }
    {
        RoomServerConfig config;
        config.max_rooms = 2;
        World world(config);
        Games first = enter(world, 2, 0), second = enter(world, 1, 4);
        Game third(world, game_address(8), 0x1008);
        third.room.create();
        check(world.run_until([&] { return third.room.status().phase == RoomPhase::closed; }, 2'000'000) && third.room.status().reason == RoomReason::server_full, "a third room on a server for two was not refused as server_full");
        check(world.server.counters().turned_away == 1 && world.server.counters().rooms == 2, "server full: counters");
        // A join into an existing room still works, and a room that ends frees its place.
        Game joiner(world, game_address(9), 0x1009);
        joiner.room.join(second[0]->room.status().code);
        check(world.run_until([&] { return joiner.inside(); }, 2'000'000), "a full server did not let a game join an existing room");
        first[0]->room.leave();
        world.run(100'000);
        check(world.server.counters().rooms == 1 && world.count_events("room closed", "the host left") == 1, "the host's LEAVE did not close its open room");
        Game fourth(world, game_address(10), 0x100A);
        fourth.room.create();
        check(world.run_until([&] { return fourth.inside(); }, 2'000'000), "the freed place was not given to a new room");
        check(world.run_until([&] { return first[1]->room.status().phase == RoomPhase::closed; }, 1'000'000) && first[1]->room.status().reason == RoomReason::closed, "the member of a room its host left was not told `closed`");
        world.check_sum();
    }
    std::printf("full and lock: a 5th game gets `full`; a lock flag from slot 1 is ignored, the host's lock gives `started`; a 3rd room on a server for 2 gets `server_full` until a room ends\n");
}

// ---- limits ---------------------------------------------------------------------------------------------------------------------
void limits() {
    group = "limits";
    unsigned challenged = 0, busy = 0, answered_at_once = 0, answered_in_a_second = 0;
    {
        // HELLO from one address (any port): 10 at once, then "busy" as often as refusals are allowed, then nothing.
        World world;
        std::vector<std::unique_ptr<Raw>> raws;
        for (unsigned k = 0; k < 30; ++k) {
            raws.push_back(std::make_unique<Raw>(world, at(198, 51, 100, 7, 3000 + k)));
            raws[k]->send(hello_of(want_create, 100 + k, ""));
            Bytes reply;
            if (!raws[k]->reply(reply)) continue;
            if (reply.size() == room_challenge_size) { ++challenged; check(k < 10, "a HELLO beyond the burst was answered"); }
            else if (reply.size() == header_size && reply[5] == type_refuse && reply[6] == static_cast<std::uint8_t>(RoomReason::busy)) ++busy;
            else fail("a HELLO got something else than CHALLENGE or REFUSE busy");
        }
        RoomServerCounters counters = world.server.counters();
        check(challenged == 10 && busy == 5 && counters.challenges == 10 && counters.limited == 20 && counters.refused == 20, "30 HELLO at once from one address: " + number(challenged) + " challenged, " + number(busy) + " told busy");
        // ENTER shares the bucket.
        raws[0]->send(enter_of(want_create, 100, 0, ""));
        check(world.server.counters().limited == 21 && world.server.counters().bad_cookie == 0, "ENTER is not under the limit of HELLO");
        // Another address is not touched by it; and one a second comes back.
        Raw elsewhere(world, at(198, 51, 100, 8, 3000));
        elsewhere.send(hello_of(want_create, 1, ""));
        elsewhere.reply_header("HELLO from another address", room_challenge_size, type_challenge);
        world.net.advance(3'000'000);
        unsigned later = 0;
        for (unsigned k = 0; k < 10; ++k) {
            Bytes reply;
            while (raws[k]->reply(reply)) {}
            raws[k]->send(hello_of(want_create, 100 + k, ""));
            if (raws[k]->reply(reply) && reply.size() == room_challenge_size) ++later;
        }
        check(later == 3, "after 3 s the address may ask " + number(later) + " times instead of 3");
        // A RoomLink that is told "busy" says so, asks more slowly, and gets in when the bucket allows.
        Game game(world, at(198, 51, 100, 7, 2999), 0x7777);
        game.room.create();
        world.run(500'000);
        check(game.room.status().phase == RoomPhase::asking && game.room.status().reason == RoomReason::busy, "REFUSE busy is not shown while asking");
        const std::uint64_t asked = game.room.status().requests_sent;
        check(world.run_until([&] { return game.inside(); }, 6'000'000), "a game that was told busy never got in");
        check(game.room.status().reason == RoomReason::none && game.room.status().requests_sent - asked <= 8, "after busy the game kept asking fast (" + number(game.room.status().requests_sent - asked) + " more requests)");
        world.check_sum();
    }
    {
        // Guessing codes from many addresses: each gets its cookie and tries once. All of them together are answered 50
        // times at once and then 50 times a second; the rest learns nothing.
        World world;
        Games games = enter(world, 1);
        const RoomServerCounters before = world.server.counters();
        unsigned guesser = 0;
        const auto guess = [&]() {
            Raw raw(world, at(172, 16 + guesser / 60000, (guesser / 250) % 240, guesser % 250 + 1, 4000 + guesser % 1000));
            ++guesser;
            const std::string wrong = code_of_alphabet(room_code_alphabet[guesser % 30]);
            const std::uint32_t cookie = raw.cookie(want_join, guesser, wrong);
            raw.send(enter_of(want_join, guesser, cookie, wrong));
            Bytes reply;
            if (!raw.reply(reply)) return false;
            check(reply.size() == header_size && reply[5] == type_refuse && reply[6] == static_cast<std::uint8_t>(RoomReason::no_room), "a wrong code got another answer than REFUSE no_room");
            return true;
        };
        for (unsigned k = 0; k < 200; ++k) answered_at_once += guess() ? 1 : 0;
        RoomServerCounters after = world.server.counters();
        check(answered_at_once == 50 && after.wrong_code - before.wrong_code == 50 && after.limited - before.limited == 150, "200 wrong codes at once: " + number(answered_at_once) + " answered");
        for (unsigned ms = 0; ms < 1000; ++ms) {
            world.net.advance(1000);
            answered_in_a_second += guess() ? 1 : 0;
        }
        after = world.server.counters();
        check(answered_in_a_second >= 49 && answered_in_a_second <= 51, "1000 wrong codes in one second: " + number(answered_in_a_second) + " answered");
        check(after.wrong_code - before.wrong_code == 50 + answered_in_a_second && after.limited - before.limited == 1200 - 50 - answered_in_a_second && after.rooms == 1 && after.members == 1,
              "wrong codes: counters");
        // The right code is not under that limit.
        Game friend_(world, game_address(1), 0x1001);
        friend_.room.join(games[0]->room.status().code);
        check(world.run_until([&] { return friend_.inside(); }, 2'000'000), "the right code was not taken while wrong ones are limited");
        world.check_sum();
    }
    unsigned passed_at_once = 0;
    {
        // FWD per member: a bucket of 1000, refilled 1000 a second.
        World world;
        Games games = enter(world, 2);
        for (auto& game : games) game->paused = true;
        Raw member0(world, game_address(0)), member1(world, game_address(1));
        const RoomServerCounters before = world.server.counters();
        for (unsigned k = 0; k < 1500; ++k) member0.send(forward_of(0, 1, games[0]->room.token(), 100));
        RoomServerCounters after = world.server.counters();
        passed_at_once = static_cast<unsigned>(after.forwarded - before.forwarded);
        check(passed_at_once == 1000 && after.limited - before.limited == 500 && world.net.waiting(game_address(1)) == 1000, "1500 FWD at once: " + number(passed_at_once) + " passed");
        world.net.advance(100'000);
        for (unsigned k = 0; k < 300; ++k) member0.send(forward_of(0, 1, games[0]->room.token(), 100));
        after = world.server.counters();
        check(after.forwarded - before.forwarded == 1100 && after.limited - before.limited == 700, "0.1 s later " + number(after.forwarded - before.forwarded - 1000) + " more passed instead of 100");
        // The other member has its own bucket.
        member1.send(forward_of(1, 0, games[1]->room.token(), 100));
        check(world.server.counters().forwarded - before.forwarded == 1101, "one member's flood used up another member's allowance");
        world.check_sum();
    }
    {
        // 100,000 forged source addresses: the server remembers 1024 of them, allocates nothing, and goes on working.
        World world;
        Games games = enter(world, 2);
        world.watch = true;
        watched_allocations = 0;
        const Bytes hello = hello_of(want_create, 9, "");
        for (unsigned k = 0; k < 100'000; ++k) {
            world.net.send(at(11, (k >> 16) & 0xFF, (k >> 8) & 0xFF, k & 0xFF, 1024 + k % 60000), server_address, hello.data(), hello.size());
            if (k % 1000 == 999) world.poll_server();
        }
        world.watch = false;
        const RoomServerCounters counters = world.server.counters();
        check(watched_allocations == 0, "the server allocated under a flood of forged sources (" + number(static_cast<std::uint64_t>(watched_allocations)) + " times)");
        // Every forged HELLO is answered (16 bytes for 64, to nobody); the two before them were the games' own.
        check(counters.challenges == 100'000 + 2 && counters.rooms == 1 && counters.members == 2 && world.net.to_nowhere == 100'000, "the flood: challenges or rooms are not as expected");
        const Bytes payload = payload_of(0, 1, 64);
        check(games[0]->room.send_to(game_address(1), payload.data(), payload.size()), "send_to after the flood");
        world.run(600'000);
        check(games[1]->got.size() == 1 && games[1]->got[0].bytes == payload && games[0]->inside() && games[1]->inside(), "after the flood the room no longer works");
        Game third(world, game_address(2), 0x1002);
        third.room.join(games[0]->room.status().code);
        check(world.run_until([&] { return third.inside(); }, 2'000'000), "after the flood nobody can join");
        world.check_sum();
    }
    std::printf("limits: 30 HELLO at once from one address: %u challenged, %u told busy, 15 dropped; wrong codes from 1200 addresses: %u answered at once, %u in the next second; 1500 FWD at once: %u passed; 100000 forged sources: no allocation, the room works\n",
                challenged, busy, answered_at_once, answered_in_a_second, passed_at_once);
}

// ---- expiry ---------------------------------------------------------------------------------------------------------------------
void expiry() {
    group = "expiry";
    {
        // Open room: a member that is silent for 10 s goes, and its slot is free again.
        World world;
        Games games = enter(world, 3);
        games[1]->paused = true;
        world.run(9'500'000);
        check(world.server.counters().members == 3, "a member silent for 9.5 s is gone already");
        world.run(1'000'000);
        check(world.server.counters().members == 2 && world.server.counters().members_expired == 1 && world.count_events("player left", "not heard for 10 s") == 1, "a member silent for 10.5 s is still there");
        check(world.run_until([&] { return !games[0]->room.status().table.present[1] && !games[2]->room.status().table.present[1]; }, 600'000), "the others' tables still show the member that went");
        Game newcomer(world, game_address(5), 0x1005);
        newcomer.room.join(games[0]->room.status().code);
        check(world.run_until([&] { return newcomer.inside(); }, 2'000'000) && newcomer.room.status().slot == 1, "the freed slot was not given to the next joiner");
        // The one that hung comes back. By its own clock the server has been silent for longer than 5 s: `lost`. Had it
        // sent its next KEEP instead, the server would have told it that the membership is gone.
        Raw former(world, game_address(1));
        former.send(message(type_keep, 1, 0, games[1]->room.token(), 44));
        former.refused_with("KEEP of a member that was removed", RoomReason::closed, games[1]->room.token());
        games[1]->paused = false;
        world.step();
        check(games[1]->room.status().phase == RoomPhase::closed && games[1]->room.status().reason == RoomReason::lost, "a game that hung for 11 s does not say that it lost the server");
        check(world.server.counters().members == 3 && world.server.counters().rooms == 1, "the room after an expiry and a new join");
        world.check_sum();
    }
    {
        // Locked room: 30 s.
        World world;
        Games games = enter(world, 3);
        games[0]->room.lock();
        world.run(500'000);
        games[1]->paused = true;
        world.run(29'000'000);
        check(world.server.counters().members == 3, "a member of a locked room silent for 29 s is gone already");
        world.run(2'000'000);
        check(world.server.counters().members == 2 && world.count_events("player left", "not heard for 30 s") == 1, "a member of a locked room silent for 31 s is still there");
        // The host of a locked room may go: the room stays for the others.
        games[0]->paused = true;
        world.run(31'000'000);
        check(world.server.counters().members == 1 && world.server.counters().rooms == 1 && games[2]->inside(), "a locked room did not outlive its host");
        // The last one leaves: the room ends at once.
        games[2]->room.leave();
        world.run(10'000);
        check(world.server.counters().rooms == 0 && world.server.counters().members == 0 && world.count_events("room closed", "everybody left") == 1, "an empty room was not closed");
        check(games[2]->room.status().phase == RoomPhase::closed && games[2]->room.status().reason == RoomReason::left, "leave() did not close the RoomLink with `left`");
        check(world.server.counters().members_left == 1 && world.server.counters().leaves_late == 2 && world.server.counters().not_member == 0,
              "LEAVE is sent three times: one leaves, two find no member and are no refusals");
    }
    {
        // The host of an open room falls silent: the room is closed and the others are told.
        World world;
        Games games = enter(world, 3);
        games[0]->paused = true;
        world.run(10'500'000);
        check(world.server.counters().rooms == 0 && world.server.counters().members == 0 && world.count_events("room closed", "the host was not heard for 10 s") == 1, "an open room outlived its silent host");
        check(world.run_until([&] { return games[1]->room.status().phase == RoomPhase::closed && games[2]->room.status().phase == RoomPhase::closed; }, 600'000) &&
                  games[1]->room.status().reason == RoomReason::closed && games[2]->room.status().reason == RoomReason::closed,
              "the members of a closed room were not told `closed`");
        check(world.server.counters().not_member == 2, "each former member is refused once, then it stops");
        // A former member's FWD is answered the same way.
        Raw former(world, game_address(1));
        former.send(forward_of(1, 2, games[1]->room.token(), 40));
        former.refused_with("FWD of a former member", RoomReason::closed, games[1]->room.token());
        check(world.server.idle_ms() == 1000, "idle_ms after the last room");
        world.check_sum();
    }
    {
        // A room through which nothing passes for 30 s is closed, whoever is still in it (shown with a longer silence
        // limit for members, so that it is this rule that acts).
        RoomServerConfig config;
        config.locked_silent_us = 60'000'000;
        World world(config);
        Games games = enter(world, 2);
        games[0]->room.lock();
        world.run(500'000);
        for (auto& game : games) game->paused = true;
        world.run(29'000'000);
        check(world.server.counters().rooms == 1 && world.server.counters().members == 2, "a room idle for 29 s is closed already");
        check(world.server.idle_ms() > 0 && world.server.idle_ms() <= 1000, "idle_ms before the idle limit");
        world.run(2'000'000);
        check(world.server.counters().rooms == 0 && world.server.counters().members == 0 && world.count_events("room closed", "nothing passed for 30 s") == 1 && world.server.counters().members_expired == 0,
              "a room idle for 31 s was not closed by the idle rule");
    }
    {
        // The server stops answering: `lost` after 5 s. And a server that never answers: `no_answer` when a limit is set.
        World world;
        Games games = enter(world, 2);
        world.net.cut(game_address(0), server_address, true);
        world.run(4'700'000);
        check(games[0]->inside(), "a RoomLink gave up before 5 s without STATE");
        world.run(600'000);
        check(games[0]->room.status().phase == RoomPhase::closed && games[0]->room.status().reason == RoomReason::lost && games[1]->inside(), "no `lost` after 5 s without STATE");
        World nowhere;
        nowhere.net.cut(game_address(0), server_address, true);
        Game patient(nowhere, game_address(1), 0x1001), hasty(nowhere, game_address(0), 0x1000, 2'000'000);
        nowhere.net.cut(game_address(1), server_address, true);
        patient.room.create();
        hasty.room.join(code_of_alphabet('7'));
        nowhere.run(1'900'000);
        check(hasty.room.status().phase == RoomPhase::asking, "gave up before give_up_us");
        nowhere.run(200'000);
        check(hasty.room.status().phase == RoomPhase::closed && hasty.room.status().reason == RoomReason::no_answer && hasty.room.status().requests_sent == 8, "no `no_answer` after 2 s, or not 8 requests");
        nowhere.run(20'000'000);
        check(patient.room.status().phase == RoomPhase::asking && patient.room.status().requests_sent >= 85, "a RoomLink without a limit stopped asking");
        // A code that cannot be one is refused before anything is sent.
        Game typo(nowhere, game_address(2), 0x1002);
        typo.room.join("K7Q2-M9X");
        check(typo.room.status().phase == RoomPhase::closed && typo.room.status().reason == RoomReason::no_room && typo.room.status().requests_sent == 0, "join() with a malformed code");
    }
    std::printf("expiry: open room 10 s, locked room 30 s, the slot is free again; a silent host closes an open room and the others get `closed`; idle room 30 s; RoomLink `lost` after 5 s, `no_answer` after give_up_us (8 requests in 2 s)\n");
}

// ---- moved ----------------------------------------------------------------------------------------------------------------------
void moved() {
    group = "moved";
    World world;
    Games games = enter(world, 3);
    const Address new_address = at(10, 0, 2, 1, 6001); // the router gave game 1 another port
    world.net.listen(new_address);
    games[1]->link.self = new_address;
    world.run(600'000);
    check(world.server.counters().members_moved == 1 && world.count_events("player moved", "to 10.0.2.1:6001") == 1 && world.server.counters().refused == 0, "a member that sends from a new port was not moved");
    check_tables(world, games, "after the move");
    check(games[0]->room.status().table.address[1] == new_address && games[1]->room.status().self == new_address, "the tables do not show the new address");
    const Bytes there = payload_of(0, 1, 90), back = payload_of(1, 2, 70);
    check(games[0]->room.send_to(new_address, there.data(), there.size()) && games[1]->room.send_to(game_address(2), back.data(), back.size()), "send_to after the move");
    check(!games[0]->room.send_to(game_address(1), there.data(), there.size()), "the old address is still a member's");
    world.step();
    check(games[1]->got.size() == 1 && games[1]->got[0].bytes == there && games[1]->got[0].from == game_address(0) && games[2]->got.size() == 1 && games[2]->got[0].bytes == back &&
              games[2]->got[0].from == new_address,
          "forwarding to and from the moved member");
    // A FWD moves a member as well as a KEEP does.
    const Address third_address = at(10, 0, 2, 1, 6002);
    world.net.listen(third_address);
    games[1]->link.self = third_address;
    check(games[1]->room.send_to(game_address(0), back.data(), back.size()), "send_to from the third address");
    world.step();
    check(world.server.counters().members_moved == 2 && games[0]->got.size() == 1 && games[0]->got[0].bytes == back, "a FWD from a new port was not passed on, or did not move the member");
    // A stranger at yet another address who names the slot but not the token moves nobody.
    Raw stranger(world, at(10, 0, 2, 1, 6003));
    for (auto& game : games) game->paused = true;
    refused(world, "KEEP from a new address with a wrong token", &RoomServerCounters::not_member, [&] { stranger.send(message(type_keep, 1, 0, games[1]->room.token() ^ 0x100, 44)); });
    stranger.refused_with("KEEP with a wrong token", RoomReason::closed, games[1]->room.token() ^ 0x100);
    refused(world, "FWD from a new address with a wrong token", &RoomServerCounters::not_member, [&] { stranger.send(forward_of(1, 0, games[1]->room.token() + 1, 40)); });
    refused(world, "FWD from a new address with the token of another slot", &RoomServerCounters::not_member, [&] { stranger.send(forward_of(1, 0, games[2]->room.token(), 40)); });
    // An address that is a member's cannot take over another member by its token.
    Raw member2(world, game_address(2));
    refused(world, "a member claiming another member's slot and token", &RoomServerCounters::not_member, [&] { member2.send(message(type_keep, 1, 0, games[1]->room.token(), 44)); });
    check(world.server.counters().members_moved == 2, "a stranger moved a member");
    for (auto& game : games) game->paused = false;
    world.run(600'000);
    check_tables(world, games, "after the strangers");
    std::printf("moved: a member that goes on from another port is moved by its KEEP or FWD (2 moves counted and printed), forwarding goes on both ways; 4 attempts without its token refused\n");
}

// ---- the session's link ---------------------------------------------------------------------------------------------------------
// The session's socket: peers by index, the server at relay_peer. On the same simulated network as everything else, so
// the fifth node is the real RoomServer.
class IndexLink final : public Link {
public:
    IndexLink(Net& net, const std::array<Address, link_peers>& peers, unsigned self) : net_(net), peers_(peers), self_(self) {}
    bool send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept override {
        if (peer >= link_peers || peers_[peer].port == 0 || size == 0 || size > max_wire) return false;
        net_.send(peers_[self_], peers_[peer], data, size);
        return true;
    }
    int receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept override {
        Packet packet;
        while (net_.take(peers_[self_], packet)) {
            for (unsigned index = 0; index < link_peers; ++index) {
                if (!(peers_[index] == packet.from) || index == self_) continue;
                peer = index;
                const std::size_t size = std::min(capacity, packet.bytes.size());
                std::copy_n(packet.bytes.begin(), size, buffer);
                return static_cast<int>(size);
            }
        }
        return 0;
    }

private:
    Net& net_;
    std::array<Address, link_peers> peers_;
    unsigned self_;
};
Bytes session_payload(unsigned from, unsigned to, unsigned serial) {
    Bytes bytes(40 + from * 16 + to * 4 + serial);
    for (std::size_t index = 0; index < bytes.size(); ++index) bytes[index] = static_cast<std::uint8_t>(index * 5 + from * 50 + to * 9 + serial);
    bytes[0] = 'S'; bytes[1] = 'K'; bytes[2] = '2'; bytes[3] = 'N';
    return bytes;
}
struct Session {
    // `endpoints` games out of a room of `members`: with members > endpoints the game in slot 1 leaves before the start, so
    // that endpoint numbers and slots differ (endpoints 0, 1, 2 are slots 0, 2, 3).
    Session(unsigned endpoints, unsigned members, const Routes& routes, std::uint8_t block_of_0 = 0) : endpoints(endpoints), routes(routes) {
        games = enter(world, members);
        if (members > endpoints) {
            games[1]->room.leave();
            games.erase(games.begin() + 1);
            world.run(600'000);
        }
        games[0]->room.lock();
        world.run(600'000);
        std::array<Address, link_peers> peers{};
        peers[relay_peer] = server_address;
        for (unsigned k = 0; k < endpoints; ++k) {
            games[k]->paused = true; // the lobby is over: the socket is the session's now
            peers[k] = games[k]->address;
            slot[k] = static_cast<std::uint8_t>(games[k]->room.status().slot);
            token[k] = games[k]->room.token();
        }
        for (unsigned k = 0; k < endpoints; ++k) {
            sockets.push_back(std::make_unique<IndexLink>(world.net, peers, k));
            links.push_back(std::make_unique<RoomSessionLink>(*sockets[k], endpoints, k, routes, slot, token[k], k == 0 ? block_of_0 : std::uint8_t{0}));
        }
    }
    // What endpoint `k` is handed now.
    std::vector<std::pair<unsigned, Bytes>> take(unsigned k) {
        std::vector<std::pair<unsigned, Bytes>> taken;
        for (;;) {
            std::uint8_t buffer[max_wire + 1];
            unsigned peer = 99;
            const int size = links[k]->receive(peer, buffer, sizeof buffer);
            if (size <= 0) break;
            taken.push_back({peer, Bytes(buffer, buffer + size)});
        }
        return taken;
    }
    // Every endpoint sends one datagram to every other; all arrive, once, from the right endpoint.
    void exchange(const std::string& what, unsigned serial) {
        const RoomServerCounters before = world.server.counters();
        unsigned relayed_pairs = 0;
        for (unsigned from = 0; from < endpoints; ++from)
            for (unsigned to = 0; to < endpoints; ++to) {
                if (from == to) continue;
                const Bytes payload = session_payload(from, to, serial);
                check(links[from]->send(to, payload.data(), payload.size()), what + ": send failed");
                relayed_pairs += routes.relayed(from, to) ? 1 : 0;
            }
        world.poll_server();
        check(world.server.counters().forwarded - before.forwarded == relayed_pairs && world.server.counters().refused == before.refused,
              what + ": the server passed on " + number(world.server.counters().forwarded - before.forwarded) + " envelopes for " + number(relayed_pairs) + " relayed datagrams");
        for (unsigned to = 0; to < endpoints; ++to) {
            const auto taken = take(to);
            check(taken.size() == endpoints - 1, what + ": endpoint " + number(to) + " was handed " + number(taken.size()) + " datagrams");
            std::set<unsigned> senders;
            for (const auto& [peer, bytes] : taken) {
                check(peer < endpoints && peer != to && senders.insert(peer).second, what + ": a datagram is attributed to a wrong endpoint");
                check(bytes == session_payload(peer, to, serial), what + ": a datagram arrived changed, or attributed to another endpoint than its sender");
            }
        }
    }
    World world;
    Games games;
    unsigned endpoints;
    Routes routes;
    std::array<std::uint8_t, max_endpoints> slot{};
    std::array<std::uint32_t, max_endpoints> token{};
    std::vector<std::unique_ptr<IndexLink>> sockets;
    std::vector<std::unique_ptr<RoomSessionLink>> links;
};
void session_link() {
    group = "session link";
    unsigned sessions = 0;
    for (unsigned endpoints = 2; endpoints <= 4; ++endpoints) {
        for (unsigned kind = 0; kind < 3; ++kind) { // all pairs through the server, some, none
            Routes routes;
            unsigned relayed = 0;
            for (unsigned a = 0; a < endpoints; ++a)
                for (unsigned b = a + 1; b < endpoints; ++b)
                    if (kind == 0 || (kind == 1 && (a + b) % 2 == 1)) { routes.set(a, b); ++relayed; }
            Session session(endpoints, endpoints, routes);
            for (unsigned serial = 0; serial < 3; ++serial) session.exchange(number(endpoints) + " endpoints, " + number(relayed) + " pairs relayed", serial);
            for (unsigned k = 0; k < endpoints; ++k) {
                unsigned through = 0;
                for (unsigned peer = 0; peer < endpoints; ++peer) through += routes.relayed(k, peer) ? 1 : 0;
                const RoomSessionCounters counters = session.links[k]->counters();
                check(counters.wrapped == 3 * through && counters.unwrapped == 3 * through && counters.refused == 0 && counters.stray_direct == 0 && counters.blocked == 0, "session link counters");
            }
            ++sessions;
        }
    }
    {
        // Endpoints 0, 1, 2 in slots 0, 2, 3.
        Routes routes;
        routes.set(0, 1);
        routes.set(1, 2);
        routes.set(0, 2);
        Session session(3, 4, routes);
        check(session.slot[0] == 0 && session.slot[1] == 2 && session.slot[2] == 3, "the slots are not 0, 2, 3");
        session.exchange("slots 0, 2, 3", 1);
        Routes mixed;
        mixed.set(1, 2);
        Session second(3, 4, mixed);
        second.exchange("slots 0, 2, 3, one pair relayed", 2);
        sessions += 2;
    }
    unsigned cases = 0;
    {
        // Three endpoints; 0-1 and 1-2 through the server, 0-2 direct.
        Routes routes;
        routes.set(0, 1);
        routes.set(1, 2);
        Session session(3, 3, routes);
        Net& net = session.world.net;
        const Address a0 = game_address(0), a1 = game_address(1), a2 = game_address(2);
        const std::uint32_t t0 = session.token[0];
        const Bytes content = session_payload(1, 0, 0);
        const auto envelope = [&](unsigned from_slot, unsigned to_slot, std::uint32_t token, const Bytes& inside) {
            Bytes bytes = message(type_forward, static_cast<std::uint8_t>(from_slot), static_cast<std::uint8_t>(to_slot), token, header_size);
            bytes.insert(bytes.end(), inside.begin(), inside.end());
            return bytes;
        };
        const auto refuses = [&](const std::string& what, const Address& from, const Bytes& bytes, std::uint64_t RoomSessionCounters::*counter = &RoomSessionCounters::refused) {
            const RoomSessionCounters before = session.links[0]->counters();
            net.send(from, a0, bytes.data(), bytes.size());
            check(session.take(0).empty(), what + ": the Endpoint was handed something");
            const RoomSessionCounters after = session.links[0]->counters();
            check(after.*counter == before.*counter + 1 && after.unwrapped == before.unwrapped, what + ": not counted where it belongs");
            ++cases;
        };
        refuses("an envelope with a wrong token", server_address, envelope(1, 0, t0 ^ 1, content));
        refuses("an envelope with another member's token", server_address, envelope(1, 0, session.token[1], content));
        refuses("an envelope for another slot", server_address, envelope(1, 1, t0, content));
        refuses("an envelope from the own slot", server_address, envelope(0, 0, t0, content));
        refuses("an envelope from an empty slot", server_address, envelope(3, 0, t0, content));
        refuses("an envelope from slot 200", server_address, envelope(200, 0, t0, content));
        refuses("an envelope from a peer whose pair is direct", server_address, envelope(2, 0, t0, session_payload(2, 0, 0)));
        refuses("an envelope whose content is no session datagram", server_address, envelope(1, 0, t0, Bytes(40, 'x')));
        refuses("an envelope with 3 bytes of content", server_address, envelope(1, 0, t0, Bytes{'S', 'K', '2'}));
        { Bytes bytes = envelope(1, 0, t0, content); bytes[4] = 2; refuses("an envelope of version 2", server_address, bytes); }
        { Bytes bytes = envelope(1, 0, t0, content); bytes[0] = 'Z'; refuses("something else from the server's address", server_address, bytes); }
        refuses("a STATE from the server with another token", server_address, message(type_state, 0, 0, t0 ^ 1, 44));
        // What the lobby left on its way: the server's last STATE, and a lobby datagram a member still repeats (through the
        // server, whatever the session's route of that pair is). Dropped, and counted as that, not as a fault.
        refuses("the server's last STATE", server_address, message(type_state, 0, 0, t0, 44), &RoomSessionCounters::lobby_late);
        refuses("a late lobby datagram (relayed pair)", server_address, envelope(1, 0, t0, Bytes{'S', 'K', '2', 'L', 2, 4, 0, 0}), &RoomSessionCounters::lobby_late);
        refuses("a late lobby datagram (direct pair)", server_address, envelope(2, 0, t0, Bytes{'S', 'K', '2', 'L', 2, 4, 0, 0}), &RoomSessionCounters::lobby_late);
        refuses("REFUSE closed with another token", server_address, message(type_refuse, 7, room_version, t0 ^ 1, 12));
        refuses("an envelope that comes from a peer (relayed pair)", a1, envelope(1, 0, t0, content));
        refuses("an envelope that comes from a peer (direct pair)", a2, envelope(2, 0, t0, session_payload(2, 0, 0)));
        refuses("a plain datagram from a peer whose pair is relayed", a1, content, &RoomSessionCounters::stray_direct);
        refuses("REFUSE closed with this member's token", server_address, message(type_refuse, 7, room_version, t0, 12), &RoomSessionCounters::server_closed);
        // The same through the real server, which knows nothing of routes or content and passes both on.
        const RoomSessionCounters before = session.links[0]->counters();
        const std::uint64_t forwarded = session.world.server.counters().forwarded;
        const Bytes unrelayed = envelope(session.slot[2], session.slot[0], session.token[2], session_payload(2, 0, 0));
        net.send(a2, server_address, unrelayed.data(), unrelayed.size());
        const Bytes junk(40, 'x');
        check(session.links[1]->send(0, junk.data(), junk.size()), "send of something that is no session datagram");
        session.world.poll_server();
        check(session.world.server.counters().forwarded == forwarded + 2 && session.take(0).empty() && session.links[0]->counters().refused == before.refused + 2,
              "an unrelayed pair's envelope and a content without the session's magic, through the real server");
        cases += 2;
        // A plain datagram from the direct peer passes; an oversized one is no session datagram.
        const Bytes plain = session_payload(2, 0, 5);
        net.send(a2, a0, plain.data(), plain.size());
        const Bytes oversized(max_datagram + 1, 'S');
        net.send(a2, a0, oversized.data(), oversized.size());
        net.send(at(192, 0, 2, 50, 50), a0, plain.data(), plain.size()); // from nobody
        const auto taken = session.take(0);
        check(taken.size() == 1 && taken[0].first == 2 && taken[0].second == plain, "a plain datagram from a direct peer");
        // Nothing to itself, to an endpoint that is not there, or larger than a session datagram.
        check(!session.links[0]->send(0, plain.data(), plain.size()) && !session.links[0]->send(3, plain.data(), plain.size()) && !session.links[0]->send(1, oversized.data(), oversized.size()) &&
                  !session.links[0]->send(1, plain.data(), 0),
              "send() took what it must not");
        // The room ends (nothing passed for 30 s): the server says so to the next envelope, and the link counts it.
        session.world.run(31'000'000);
        check(session.world.server.counters().rooms == 0, "the room of a silent session was not closed");
        check(session.links[1]->send(0, content.data(), content.size()), "send after the room has ended");
        session.world.poll_server();
        unsigned peer = 0;
        std::uint8_t buffer[64];
        check(session.links[1]->receive(peer, buffer, sizeof buffer) == 0 && session.links[1]->counters().server_closed == 1, "the server's `closed` was not counted by the session link");
        ++cases;
    }
    {
        // The test block: endpoint 0 has no plain path to endpoint 2 (their pair is direct).
        Routes routes;
        routes.set(0, 1);
        Session session(3, 3, routes, 0b100);
        const Bytes plain = session_payload(0, 2, 0), relayed = session_payload(0, 1, 0);
        check(session.links[0]->send(2, plain.data(), plain.size()) && session.links[0]->counters().blocked == 1 && session.take(2).empty(), "a blocked plain datagram was sent");
        const Bytes back = session_payload(2, 0, 0);
        check(session.links[2]->send(0, back.data(), back.size()) && session.take(0).empty() && session.links[0]->counters().blocked == 2, "a plain datagram from a blocked endpoint was taken");
        check(session.links[0]->send(1, relayed.data(), relayed.size()), "send to the relayed peer");
        session.world.poll_server();
        const auto taken = session.take(1);
        check(taken.size() == 1 && taken[0].first == 0 && taken[0].second == relayed && session.links[0]->counters().blocked == 2, "the block touched what is relayed");
        cases += 2;
    }
    std::printf("session link: %u sessions of 2, 3 and 4 endpoints (all pairs through the server, some, none; slots 0,2,3 for endpoints 0,1,2), every datagram once from the right endpoint; %u refusals, strays and blocks counted\n",
                sessions, cases);
}

// ---- loss and blackout ----------------------------------------------------------------------------------------------------------
void loss_and_blackout() {
    group = "loss and blackout";
    std::uint64_t requests = 0;
    {
        World world;
        world.net.loss_percent = 30;
        world.net.duplicate_percent = 5;
        Games games;
        games.push_back(std::make_unique<Game>(world, game_address(0), 0x1000));
        games[0]->room.create();
        check(world.run_until([&] { return games[0]->inside(); }, 30'000'000), "with 30 % loss the creator never got its room");
        for (unsigned k = 1; k < 4; ++k) {
            games.push_back(std::make_unique<Game>(world, game_address(k), 0x1000 + k));
            games[k]->room.join(games[0]->room.status().code);
        }
        check(world.run_until([&] { return games[1]->inside() && games[2]->inside() && games[3]->inside(); }, 30'000'000), "with 30 % loss not everybody got in");
        const auto agree = [&] {
            for (const auto& game : games)
                if (!game->inside() || !(game->room.status().table == games[0]->room.status().table)) return false;
            unsigned present = 0;
            for (unsigned slot = 0; slot < room_slots; ++slot) present += games[0]->room.status().table.present[slot] ? 1 : 0;
            return present == 4;
        };
        check(world.run_until(agree, 10'000'000), "with 30 % loss the tables never agreed");
        // 60 more seconds of it: everybody stays, the tables stay, and payloads that arrive are right.
        unsigned sent = 0;
        for (unsigned second = 0; second < 60; ++second) {
            for (unsigned from = 0; from < 4; ++from) {
                const Bytes payload = payload_of(from, (from + 1) % 4, 100 + second);
                check(games[from]->room.send_to(game_address((from + 1) % 4), payload.data(), payload.size()), "send_to under loss");
                ++sent;
            }
            world.run(1'000'000);
        }
        check(agree(), "under 60 s of 30 % loss a member dropped out or the tables differ");
        check_tables(world, games, "under loss");
        std::size_t arrived = 0;
        for (unsigned to = 0; to < 4; ++to) {
            for (const Packet& packet : games[to]->got) {
                const unsigned from = (to + 3) % 4;
                check(packet.from == game_address(from) && packet.bytes.size() >= 100 && packet.bytes == payload_of(from, to, packet.bytes.size()), "a payload arrived changed under loss");
            }
            arrived += games[to]->got.size();
        }
        // Two legs of 30 % loss, 5 % duplicates on each: about half arrive.
        check(arrived > sent / 3 && arrived < sent, "under loss " + number(arrived) + " of " + number(sent) + " payloads arrived");
        const RoomServerCounters counters = world.server.counters();
        check(counters.rooms == 1 && counters.members == 4 && counters.rooms_opened == 1 && counters.members_joined == 4 && counters.members_expired == 0, "loss made rooms or members that should not be");
        for (const auto& game : games) requests += game->room.status().requests_sent;
        world.check_sum();
    }
    {
        World world;
        Games games = enter(world, 3);
        // 3 s without a path to the server: nothing is lost but those seconds.
        world.net.cut(game_address(2), server_address, true);
        world.run(3'000'000);
        world.net.cut(game_address(2), server_address, false);
        world.run(600'000);
        check(games[2]->inside() && world.server.counters().members == 3 && world.server.counters().members_expired == 0, "a 3 s blackout cost a membership");
        check_tables(world, games, "after a 3 s blackout");
        const Bytes payload = payload_of(2, 0, 33);
        check(games[2]->room.send_to(game_address(0), payload.data(), payload.size()), "send_to after the blackout");
        world.step();
        check(games[0]->got.size() == 1 && games[0]->got[0].bytes == payload, "forwarding after a 3 s blackout");
        // 12 s: the server has removed the member (10 s), and the game has given the server up (5 s).
        world.net.cut(game_address(2), server_address, true);
        world.run(12'000'000);
        world.net.cut(game_address(2), server_address, false);
        world.run(600'000);
        check(world.server.counters().members == 2 && world.server.counters().members_expired == 1 && world.count_events("player left", "not heard for 10 s") == 1, "a 12 s blackout did not end the membership");
        check(games[2]->room.status().phase == RoomPhase::closed && games[2]->room.status().reason == RoomReason::lost, "the game did not notice that the server was gone for 12 s");
        check(games[0]->inside() && games[1]->inside() && !games[0]->room.status().table.present[2], "the others after the blackout");
    }
    std::printf("loss and blackout: with 30 %% loss and 5 %% duplicates 4 games enter (%llu requests) and stay 60 s with equal tables; a 3 s blackout keeps the membership, a 12 s one ends it\n",
                static_cast<unsigned long long>(requests));
}

} // namespace

int main() {
    codes();
    entering();
    forwarding();
    refusals();
    turning_away();
    limits();
    expiry();
    moved();
    session_link();
    loss_and_blackout();
    group = "no amplification";
    check(all_server_out <= all_server_in && all_server_out_bytes <= all_server_in_bytes, "the server sent more than it received");
    std::printf("no amplification: the server received %llu datagrams (%llu bytes) and sent %llu (%llu bytes); every one sent was caused by one received, alone, no larger, and to another address only as an envelope of the same size\n",
                static_cast<unsigned long long>(all_server_in), static_cast<unsigned long long>(all_server_in_bytes), static_cast<unsigned long long>(all_server_out),
                static_cast<unsigned long long>(all_server_out_bytes));
    std::printf("room tests passed\n");
    return 0;
}
