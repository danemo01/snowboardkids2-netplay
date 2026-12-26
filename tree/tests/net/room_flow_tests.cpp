// A lobby and a session through a relay server, end to end, in one process on one fake clock: the real RoomServer, and per
// game the real RoomLink, Lobby (room mode), RoomSessionLink and Endpoint, over an in-memory network that is keyed by
// address like UDP is. (The room protocol by itself, its refusals and limits: room_tests.cpp. The lobby's room mode by
// itself: lobby_tests.cpp.) What is shown here is that the pieces fit: the routes the lobby finds are the routes the
// session's links use, slots and endpoints are told apart, and inputs and hashes arrive whatever the path is.
#include "sk2_net.hpp"
#include "sk2_net_lobby.hpp"
#include "sk2_net_relay.hpp"
#include "sk2_net_room.hpp"
#include "sim.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace sk2::net;
using namespace sk2::net::test;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error("room flow: " + message); }

constexpr std::uint32_t server_host = (203u << 24) | (113u << 8) | 5u; // 203.0.113.5: the server as everybody outside sees it
const Address server_address{server_host, room_default_port};
const Address loopback_server{(127u << 24) | 1u, room_default_port};   // the server as its owner's own game reaches it

// Datagrams between addresses, with delay, loss, duplicates and cuts between hosts. One oddity of the real world is in here:
// the owner of the server plays on the server's PC and reaches it at 127.0.0.1, where nobody else can reach him.
struct Net {
    struct Packet { std::uint64_t due; Address from, to; std::vector<std::uint8_t> bytes; };
    World world;
    std::vector<Packet> flying;
    std::uint64_t seed = 7, delay_us = 5'000;
    double loss = 0, duplicate = 0;
    std::set<std::pair<std::uint32_t, std::uint32_t>> cut; // (from host, to host): nothing passes
    std::uint32_t owner_host = 0;                           // the host that reaches the server at 127.0.0.1 (0: nobody)
    bool server_down = false;
    std::uint64_t to_server = 0, from_server = 0;
    double random() {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<double>(seed >> 11) / static_cast<double>(1ull << 53);
    }
    void send(Address from, Address to, const std::uint8_t* data, std::size_t size) {
        if (to == loopback_server) { // only the owner's own machine has a server there
            if (from.host != owner_host) return;
            to = server_address;
        } else if (from == server_address && to.host == owner_host && owner_host != 0) {
            from = loopback_server; // the server's answers to its owner come from where he asked
        }
        const bool via_server = to == server_address || from == server_address || from == loopback_server;
        if (via_server && server_down) return;
        // 127.0.0.1 is every machine's own: what the owner's game sends from there reaches nobody else, and what the others send
        // to "his" address stays on their own machines.
        if (owner_host != 0 && !via_server && (from.host == owner_host || to.host == owner_host)) return;
        if (to == server_address) ++to_server;
        if (from == server_address || from == loopback_server) ++from_server;
        if (cut.count({from.host, to.host}) || random() < loss) return;
        const int copies = random() < duplicate ? 2 : 1;
        for (int copy = 0; copy < copies; ++copy) flying.push_back({world.now + delay_us, from, to, std::vector<std::uint8_t>(data, data + size)});
    }
    bool take(const Address& to, Packet& out) {
        std::size_t best = flying.size();
        for (std::size_t i = 0; i < flying.size(); ++i)
            if (flying[i].to == to && flying[i].due <= world.now && (best == flying.size() || flying[i].due < flying[best].due)) best = i;
        if (best == flying.size()) return false;
        out = std::move(flying[best]);
        flying.erase(flying.begin() + static_cast<std::ptrdiff_t>(best));
        return true;
    }
};

class Node final : public AddressLink {
public:
    Node(Net& net, Address self) : net_(net), self_(self) {}
    bool send_to(const Address& to, const std::uint8_t* data, std::size_t size) noexcept override {
        net_.send(self_, to, data, size);
        return true;
    }
    int receive_from(Address& from, std::uint8_t* buffer, std::size_t capacity) noexcept override {
        Net::Packet packet;
        if (!net_.take(self_, packet)) return 0;
        from = packet.from;
        const std::size_t size = std::min(capacity, packet.bytes.size());
        std::copy_n(packet.bytes.begin(), size, buffer);
        return static_cast<int>(size);
    }
    Address& address() { return self_; } // settable: a router that gives a game a new port in the middle of a session
private:
    Net& net_;
    Address self_;
};

// What UdpLink is to a session: the endpoints by index, the relay server at relay_peer, all on one "socket".
class SeatLink final : public Link {
public:
    explicit SeatLink(Node& node) : node_(node) {}
    void set_peer(unsigned index, const Address& address) { peers_[index] = address; known_[index] = true; }
    bool send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept override {
        return peer < link_peers && known_[peer] && node_.send_to(peers_[peer], data, size);
    }
    int receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept override {
        for (unsigned attempt = 0; attempt < 64; ++attempt) {
            Address from;
            const int size = node_.receive_from(from, buffer, capacity);
            if (size <= 0) return 0;
            for (unsigned index = 0; index < link_peers; ++index)
                if (known_[index] && peers_[index] == from) { peer = index; return size; }
            ++strangers;
        }
        return 0;
    }
    std::uint64_t strangers = 0;
private:
    Node& node_;
    std::array<Address, link_peers> peers_{};
    std::array<bool, link_peers> known_{};
};

PadInput input_of(unsigned port, std::uint64_t frame) {
    return PadInput{static_cast<std::uint16_t>((frame * 7 + port * 131) & 0xFFFF), static_cast<std::int8_t>((frame + port * 3) % 100), static_cast<std::int8_t>(port)};
}
std::uint64_t hash_of(std::uint64_t frame) { return frame * 0x9E3779B97F4A7C15ull + 1; }

struct Game {
    Node node;
    TestClock clock;
    Address server; // as this game reaches it
    std::unique_ptr<RoomLink> room;
    std::unique_ptr<Lobby> lobby;
    // The session.
    std::unique_ptr<SeatLink> seat;
    std::unique_ptr<RoomSessionLink> link;
    std::unique_ptr<Endpoint> endpoint;
    unsigned self = 0, members = 0;
    Routes routes;
    std::uint64_t sent = 0;                      // local frames sent
    std::array<std::uint64_t, port_count> got{}; // per remote port: frames received in order
    std::uint64_t hashed = 0;                    // next frame to hash

    Game(Net& net, unsigned n, std::uint16_t port, std::uint8_t block, Address reach)
        : node(net, Address{(10u << 24) | (n << 8) | 1u, port}), clock(net.world, n * 1'000'003ull), server(reach) {
        RoomLinkConfig config;
        config.server = server;
        config.nonce = 5000 + n;
        room = std::make_unique<RoomLink>(config, node, clock);
        block_ = block;
    }
    void make_lobby(std::uint32_t nonce) {
        LobbyConfig config;
        config.nonce = nonce;
        config.room = true;
        config.test_block = block_;
        lobby = std::make_unique<Lobby>(config, *room, clock);
    }
    std::uint8_t block_ = 0;
};

struct Scene {
    Net net;
    Node server_node;
    TestClock server_clock;
    RoomServer server;
    std::vector<RoomEvent> events;
    std::vector<std::unique_ptr<Game>> games; // [0] hosts
    std::uint64_t session_timeout_us = 10'000'000;

    explicit Scene(unsigned members, bool owner_local = false)
        : server_node(net, server_address), server_clock(net.world, 0), server([] { RoomServerConfig c; c.secret = {11, 22, 33, 44}; return c; }(), server_node, server_clock) {
        server.on_event([this](const RoomEvent& event) { events.push_back(event); });
        for (unsigned k = 0; k < members; ++k) {
            const bool local = owner_local && k == 0;
            games.push_back(std::make_unique<Game>(net, k + 1, static_cast<std::uint16_t>(40000 + k), std::uint8_t{0}, local ? loopback_server : server_address));
            if (local) { // the owner's game sits on the server's PC: the server sees it at 127.0.0.1, which is nobody else's way to it
                games[k]->node.address() = Address{(127u << 24) | 1u, static_cast<std::uint16_t>(40000 + k)};
                net.owner_host = games[k]->node.address().host;
            }
        }
    }
    Game& host() { return *games[0]; }
    void cut_both(unsigned a, unsigned b) {
        net.cut.insert({games[a]->node.address().host, games[b]->node.address().host});
        net.cut.insert({games[b]->node.address().host, games[a]->node.address().host});
    }
    void step() {
        net.world.now += 1'000;
        server.poll();
        for (auto& game : games) {
            if (game->room) game->room->poll();
            if (game->lobby) {
                if (game->room) game->lobby->set_relay_leg_ms(game->room->status().server_ping_ms);
                game->lobby->poll();
            }
            if (game->endpoint) drive(*game);
        }
    }
    bool run(const std::function<bool()>& done, std::uint64_t limit_us) {
        const std::uint64_t end = net.world.now + limit_us;
        while (net.world.now < end) {
            step();
            if (done()) return true;
        }
        return false;
    }
    // The room: the host creates it, the others enter by its code, and every game begins its lobby when it is inside.
    void enter() {
        host().room->create();
        require(run([&] { return host().room->status().phase == RoomPhase::inside; }, 5'000'000), "the host got no room");
        host().make_lobby(900);
        host().lobby->host(lobby_delay_auto);
        const std::string code = host().room->status().code;
        for (unsigned k = 1; k < games.size(); ++k) {
            Game& game = *games[k];
            game.room->join(code);
            require(run([&] { const auto s = game.room->status(); return s.phase == RoomPhase::inside && s.table.present[0]; }, 5'000'000), "joiner " + std::to_string(k) + " did not get into the room");
            game.make_lobby(900 + k);
            game.lobby->join(game.room->status().table.address[0]);
            require(run([&] { return host().lobby->status().members == k + 1; }, 5'000'000), "joiner " + std::to_string(k) + " did not reach the host's lobby");
        }
    }
    bool decided() {
        const auto h = host().lobby->status();
        for (unsigned a = 0; a < h.members; ++a)
            for (unsigned b = a + 1; b < h.members; ++b)
                if (h.pair[a][b].path == LobbyPath::checking) return false;
        return true;
    }
    // Start: every game makes its session from the START it holds and from its seat in the room, as the game's begin_session() does.
    std::string start() {
        require(run([&] { return decided(); }, 8'000'000), "the lobby did not decide every pair");
        LobbyStart base;
        base.prologue = "battle:" + std::to_string(games.size());
        require(host().lobby->start(base), "the start was refused");
        host().room->lock();
        require(run([&] {
            for (auto& game : games) if (game->lobby->status().phase != LobbyPhase::started) return false;
            return true;
        }, 5'000'000), "the start did not reach everybody");
        // An orderly lobby: no game's room link refused anything (a join that is ahead of a table counts as early, and the
        // table is asked for at once).
        for (auto& game : games) require(game->room->status().refused == 0, "a game's room link refused datagrams of an orderly lobby");
        const Routes host_routes = host().lobby->start_message().routes; // the host's lobby is given up first in the loop below
        const std::string routes = to_text(host_routes, host().lobby->start_message().members);
        for (auto& owned : games) {
            Game& game = *owned;
            const LobbyStart start = game.lobby->start_message();
            const RoomStatus room = game.room->status();
            game.self = game.lobby->status().self;
            game.members = start.members;
            game.routes = start.routes;
            require(game.routes == host_routes, "a member's routes differ from the host's");
            game.seat = std::make_unique<SeatLink>(game.node);
            std::array<std::uint8_t, max_endpoints> slot{};
            for (unsigned k = 0; k < start.members; ++k) {
                unsigned found = room_slots;
                if (k == game.self) found = room.slot;
                else
                    for (unsigned s = 0; s < room_slots && found == room_slots; ++s)
                        if (room.table.present[s] && room.table.address[s] == start.address[k]) found = s;
                require(found < room_slots, "endpoint " + std::to_string(k) + " is not in the room's table");
                slot[k] = static_cast<std::uint8_t>(found);
                if (k != game.self) game.seat->set_peer(k, start.address[k]);
            }
            game.seat->set_peer(relay_peer, game.server);
            game.link = std::make_unique<RoomSessionLink>(*game.seat, start.members, game.self, game.routes, slot, game.room->token(), game.block_);
            Config config;
            config.endpoints = start.members;
            config.self = game.self;
            for (unsigned port = 0; port < port_count; ++port) config.port_owner[port] = start.port_owner[port];
            config.nonce = 7000 + game.self;
            config.timeout_us = session_timeout_us;
            game.lobby.reset();
            game.room.reset(); // no LEAVE: the seat on the server stays, the session's link uses it
            game.endpoint = std::make_unique<Endpoint>(config, *game.link, game.clock);
            game.endpoint->set_ready(true);
        }
        return routes;
    }
    void drive(Game& game) {
        Endpoint& ep = *game.endpoint;
        ep.poll();
        if (ep.state() != State::running) return;
        const std::uint64_t now = game.clock.now_us();
        const std::uint64_t due = now < ep.start_time_us() ? 0 : (now - ep.start_time_us()) / 33'333 + 1;
        while (game.sent < due && game.sent < frames) {
            ep.send_local(game.self, game.sent, input_of(game.self, game.sent));
            ++game.sent;
        }
        std::uint64_t committed = game.sent;
        for (unsigned port = 0; port < game.members; ++port) {
            if (port == game.self) continue;
            std::uint64_t frame = 0;
            PadInput input;
            while (ep.next(port, frame, input)) {
                require(frame == game.got[port], "a frame of port " + std::to_string(port) + " came out of order at game " + std::to_string(game.self));
                require(input == input_of(port, frame), "a frame of port " + std::to_string(port) + " arrived changed at game " + std::to_string(game.self));
                ++game.got[port];
            }
            committed = std::min(committed, game.got[port]);
        }
        while (game.hashed < committed) {
            if (ep.wants_hash(game.hashed)) ep.submit_hash(game.hashed, hash_of(game.hashed));
            ++game.hashed;
        }
    }
    std::uint64_t frames = 300;
    bool complete() {
        for (auto& game : games) {
            if (game->sent < frames) return false;
            for (unsigned port = 0; port < game->members; ++port)
                if (port != game->self && game->got[port] < frames) return false;
        }
        return true;
    }
    // Every game ran to the last frame, in order and unchanged, without an error, and compared hashes with every peer.
    void check_session(const std::string& label) {
        run([] { return false; }, 1'500'000); // the last hashes are compared a moment after the last frame
        for (auto& game : games) {
            require(game->endpoint->state() == State::running && game->endpoint->error_code() == Error::none, label + ": game " + std::to_string(game->self) + " stopped: " + game->endpoint->error());
            for (unsigned k = 0; k < game->members; ++k) {
                if (k == game->self) continue;
                const PeerStatus peer = game->endpoint->peer(k);
                require(peer.hash_verified && peer.hash_verified_frame + 60 >= frames, label + ": game " + std::to_string(game->self) + " compared no late hash with " + std::to_string(k));
            }
        }
    }
};

// The line a group prints: who talked how, and what went through the server.
void report(const char* label, Scene& scene, const std::string& routes) {
    const RoomServerCounters c = scene.server.counters();
    std::uint64_t wrapped = 0, direct_strays = 0;
    for (auto& game : scene.games) {
        wrapped += game->link->counters().wrapped;
        direct_strays += game->link->counters().stray_direct;
    }
    std::printf("room flow: %-58s routes %-13s server forwarded %6llu, refused %llu; games wrapped %llu\n", label, routes.c_str(),
                static_cast<unsigned long long>(c.forwarded), static_cast<unsigned long long>(c.refused), static_cast<unsigned long long>(wrapped));
    (void)direct_strays;
}

void all_through_the_server() {
    for (unsigned members = 2; members <= 4; ++members) {
        Scene scene(members);
        for (unsigned a = 0; a < members; ++a)
            for (unsigned b = a + 1; b < members; ++b) scene.cut_both(a, b); // no game reaches another: only the server
        scene.enter();
        const std::string routes = scene.start();
        const std::string expected = members == 2 ? "0-1" : members == 3 ? "0-1,0-2,1-2" : "0-1,0-2,0-3,1-2,1-3,2-3";
        require(routes == expected, "with every pair cut the routes are " + routes);
        const std::uint64_t before = scene.server.counters().forwarded;
        require(scene.run([&] { return scene.complete(); }, 30'000'000), std::to_string(members) + " games through the server did not finish");
        scene.check_session("all through the server");
        const RoomServerCounters c = scene.server.counters();
        require(c.forwarded > before + 300ull * members * (members - 1) / 2 && c.refused == 0, "the server did not carry the session");
        for (auto& game : scene.games) {
            const RoomSessionCounters r = game->link->counters();
            require(r.wrapped > 300 && r.unwrapped > 300 && r.refused == 0 && r.stray_direct == 0, "a game's link did not go through the server only");
        }
        report((std::to_string(members) + " games, no pair reaches each other").c_str(), scene, routes);
    }
}

void all_direct() {
    Scene scene(3);
    scene.enter();
    const std::string routes = scene.start();
    require(routes == "-", "three games that reach each other have the routes " + routes);
    const std::uint64_t before = scene.server.counters().forwarded;
    require(scene.run([&] { return scene.complete(); }, 30'000'000), "three direct games did not finish");
    scene.check_session("all direct");
    require(scene.server.counters().forwarded == before, "the server carried datagrams of a session whose pairs are all direct");
    for (auto& game : scene.games) require(game->link->counters().wrapped == 0 && game->link->counters().unwrapped == 0, "a direct session used the envelope");
    // The server stops: a session without a relayed pair does not notice.
    scene.net.server_down = true;
    scene.frames = 600;
    require(scene.run([&] { return scene.complete(); }, 30'000'000), "three direct games stopped when the server did");
    scene.check_session("all direct, server gone");
    report("3 games that all reach each other; then the server stops", scene, routes);
}

void mixed() {
    // Four games; 0<->1 and 2<->3 have no path. One game left the lobby before the start, so that endpoints and slots differ.
    Scene scene(4);
    scene.cut_both(0, 1);
    scene.cut_both(2, 3);
    scene.enter();
    // A fifth player came and went: slot numbers above it are not endpoint numbers any more. (Here: member 1 leaves and
    // comes back, which gives it the highest endpoint number while its slot stays the lowest free one.)
    Game& one = *scene.games[1];
    one.lobby->leave();
    one.room->leave();
    require(scene.run([&] { return scene.host().lobby->status().members == 3; }, 12'000'000), "a member that left stayed in the roster");
    one.lobby.reset();
    {
        RoomLinkConfig config;
        config.server = one.server;
        config.nonce = 6001;
        one.room = std::make_unique<RoomLink>(config, one.node, one.clock);
    }
    one.room->join(scene.host().room->status().code);
    require(scene.run([&] { const auto s = one.room->status(); return s.phase == RoomPhase::inside && s.table.present[0]; }, 5'000'000), "the member did not get back into the room");
    one.make_lobby(950);
    one.lobby->join(one.room->status().table.address[0]);
    require(scene.run([&] { return scene.host().lobby->status().members == 4; }, 5'000'000), "the member did not get back into the lobby");
    const std::string routes = scene.start();
    // Endpoints now: 0 host, 1 = game 2, 2 = game 3, 3 = game 1. Cut pairs in endpoint numbers: 0-3 and 1-2.
    require(routes == "0-3,1-2", "the routes of the mixed lobby are " + routes);
    require(one.self == 3 && one.room == nullptr, "the member that came back is not endpoint 3");
    require(scene.run([&] { return scene.complete(); }, 30'000'000), "the mixed session did not finish");
    scene.check_session("mixed");
    for (auto& game : scene.games) {
        const RoomSessionCounters r = game->link->counters();
        require(r.wrapped > 300 && r.unwrapped > 300 && r.refused == 0, "mixed: every game has exactly one relayed pair, and uses it");
    }
    report("4 games, two pairs through the server, slots != endpoints", scene, routes);
}

void owner_on_the_server_pc() {
    // The server's owner plays on the same PC: his game asks 127.0.0.1, and the address the server sees for him (127.0.0.1) is
    // nobody else's way to him. His pairs go through the server; the two friends reach each other.
    Scene scene(3, true);
    scene.enter();
    const std::string routes = scene.start();
    require(routes == "0-1,0-2", "with the owner on the server's PC the routes are " + routes);
    require(scene.run([&] { return scene.complete(); }, 30'000'000), "the session with the owner on the server's PC did not finish");
    scene.check_session("owner local");
    report("3 games, the host plays on the server's PC (127.0.0.1)", scene, routes);
}

void bad_network() {
    // 20 % loss and 5 % duplicates on every link, the server's too; then one member loses the server for 1.5 s.
    Scene scene(3);
    scene.cut_both(0, 1);
    scene.cut_both(0, 2);
    scene.cut_both(1, 2);
    scene.net.loss = 0.2;
    scene.net.duplicate = 0.05;
    scene.enter();
    const std::string routes = scene.start();
    require(routes == "0-1,0-2,1-2", "bad network: the routes are " + routes);
    require(scene.run([&] { return scene.games[2]->sent >= 100; }, 30'000'000), "bad network: the session did not get going");
    const std::uint32_t far = scene.games[2]->node.address().host;
    scene.net.cut.insert({far, server_host});
    scene.net.cut.insert({server_host, far});
    scene.run([] { return false; }, 1'500'000);
    scene.net.cut.erase({far, server_host});
    scene.net.cut.erase({server_host, far});
    require(scene.run([&] { return scene.complete(); }, 60'000'000), "bad network: the session did not finish after the blackout");
    scene.check_session("bad network");
    report("3 games through the server, 20 % loss, a 1.5 s blackout", scene, routes);
}

void moved_and_stopped() {
    // A member whose router gives it a new port in the middle of the session: everything it has goes through the server, which
    // moves it (its token says who it is); nobody notices.
    {
        Scene scene(2);
        scene.cut_both(0, 1);
        scene.enter();
        const std::string routes = scene.start();
        require(scene.run([&] { return scene.games[1]->sent >= 100; }, 30'000'000), "moved: the session did not get going");
        scene.games[1]->node.address().port = 45555;
        require(scene.run([&] { return scene.complete(); }, 30'000'000), "moved: the session did not finish after the member's port changed");
        scene.check_session("moved");
        require(scene.server.counters().members_moved == 1, "moved: the server did not move the member");
        bool said = false;
        for (const auto& event : scene.events) said = said || std::string(event.kind) == "player moved";
        require(said, "moved: no line for the console");
        report("2 games through the server; one gets a new port midway", scene, routes);
    }
    // The server stops in the middle of a session that goes through it: the games lose each other by the session's own rule.
    {
        Scene scene(2);
        scene.session_timeout_us = 2'000'000;
        scene.cut_both(0, 1);
        scene.enter();
        const std::string routes = scene.start();
        require(scene.run([&] { return scene.games[1]->sent >= 100; }, 30'000'000), "stopped: the session did not get going");
        scene.net.server_down = true;
        require(scene.run([&] { return scene.games[0]->endpoint->state() == State::failed && scene.games[1]->endpoint->state() == State::failed; }, 6'000'000),
                "stopped: the games went on without the server that carried them");
        require(scene.games[0]->endpoint->error_code() == Error::timeout && scene.games[1]->endpoint->error_code() == Error::timeout, "stopped: not a timeout");
        report("2 games through the server; the server stops: both time out", scene, routes);
    }
}

} // namespace

int main() {
    try {
        all_through_the_server();
        all_direct();
        mixed();
        owner_on_the_server_pc();
        bad_network();
        moved_and_stopped();
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "FAILED: %s\n", failure.what());
        return 1;
    }
    std::puts("room flow tests passed");
    return 0;
}
