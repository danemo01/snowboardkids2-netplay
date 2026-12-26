// The netplay lobby (include/sk2_net_lobby.hpp) on a simulated network of addresses: delay, jitter (so: reordering), loss,
// duplication and cut links, in one process on one fake clock. Part of sk2-net-test (group "lobby").
#include "sim.hpp"
#include "sk2_net_lobby.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace sk2::net;
using namespace sk2::net::test;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error("lobby: " + message); }

std::uint32_t crc32(const std::uint8_t* data, std::size_t size) {
    std::uint32_t value = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        value ^= data[i];
        for (int bit = 0; bit < 8; ++bit) value = (value >> 1) ^ (0xEDB88320u & (0u - (value & 1u)));
    }
    return value ^ 0xFFFFFFFFu;
}
void seal(std::vector<std::uint8_t>& bytes) { // recompute the trailer of a datagram that was edited
    const std::uint32_t check = crc32(bytes.data(), bytes.size() - 4);
    for (int i = 0; i < 4; ++i) bytes[bytes.size() - 4 + i] = static_cast<std::uint8_t>(check >> (8 * i));
}

struct Net {
    struct Packet { std::uint64_t due; Address from, to; std::vector<std::uint8_t> bytes; };
    World world;
    std::vector<Packet> flying;
    std::uint64_t seed = 1, delay_us = 5'000, jitter_us = 0;
    double loss = 0, duplicate = 0;
    std::set<std::pair<std::uint32_t, std::uint32_t>> cut; // (from host, to host): nothing passes
    std::map<std::uint32_t, std::uint64_t> far;             // a host that is this much further away, each way
    std::vector<Packet> log;                                // everything sent, for the tests that edit datagrams
    double random() {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<double>(seed >> 11) / static_cast<double>(1ull << 53);
    }
    void send(const Address& from, const Address& to, const std::uint8_t* data, std::size_t size) {
        log.push_back({world.now, from, to, std::vector<std::uint8_t>(data, data + size)});
        if (log.size() > 4000) log.erase(log.begin(), log.begin() + 2000);
        if (cut.count({from.host, to.host}) || random() < loss) return;
        const int copies = random() < duplicate ? 2 : 1;
        for (int copy = 0; copy < copies; ++copy)
            flying.push_back({world.now + delay_us + (far.count(from.host) ? far[from.host] : 0) + (far.count(to.host) ? far[to.host] : 0) +
                              static_cast<std::uint64_t>(random() * static_cast<double>(jitter_us)), from, to,
                              std::vector<std::uint8_t>(data, data + size)});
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
    const Address& address() const { return self_; }
private:
    Net& net_;
    Address self_;
};

// What the next programs are made with (the room-mode tests set these; everything else leaves them alone).
bool scene_room = false;                        // LobbyConfig::room
std::array<std::uint8_t, 8> scene_block{};      // LobbyConfig::test_block of program n - 1
struct SceneBuild { std::uint64_t build = 0; std::uint8_t platform = lobby_platform_linux; bool any = false; };
std::array<SceneBuild, 8> scene_build{};        // LobbyConfig::build and platform of program n - 1

// One program: an address (10.0.0.<n>:<port>), its link, its lobby.
struct Program {
    Node node;
    TestClock clock;
    Lobby lobby;
    Program(Net& net, unsigned n, std::uint16_t port, std::uint32_t nonce)
        : node(net, Address{(10u << 24) | n, port}), clock(net.world, 0),
          lobby([&] {
              LobbyConfig c;
              c.nonce = nonce;
              c.room = scene_room;
              c.test_block = scene_block[(n - 1) % scene_block.size()];
              c.build = scene_build[(n - 1) % scene_build.size()].build;
              c.platform = scene_build[(n - 1) % scene_build.size()].platform;
              c.any_build = scene_build[(n - 1) % scene_build.size()].any;
              return c;
          }(), node, clock) {}
};

struct Scene {
    Net net;
    std::vector<std::unique_ptr<Program>> programs; // [0] hosts
    explicit Scene(unsigned members, std::uint8_t input_delay = 2) {
        for (unsigned k = 0; k < members; ++k) programs.push_back(std::make_unique<Program>(net, k + 1, static_cast<std::uint16_t>(k == 0 ? 7000 : 50000 + k), 1000 + k));
        programs[0]->lobby.host(input_delay);
    }
    Program& host() { return *programs[0]; }
    Program& add() {
        const unsigned k = static_cast<unsigned>(programs.size());
        programs.push_back(std::make_unique<Program>(net, k + 1, static_cast<std::uint16_t>(50000 + k), 1000 + k));
        return *programs.back();
    }
    bool run(const std::function<bool()>& done, std::uint64_t limit_us) {
        const std::uint64_t end = net.world.now + limit_us;
        while (net.world.now < end) {
            net.world.now += 10'000;
            for (auto& program : programs) program->lobby.poll();
            if (done()) return true;
        }
        return false;
    }
    // The joiners ask one after the other, so that the join order is the program order.
    void join_all() {
        for (unsigned k = 1; k < programs.size(); ++k) {
            programs[k]->lobby.join(host().node.address());
            require(run([&] { return host().lobby.status().members == k + 1; }, 30'000'000), "joiner " + std::to_string(k) + " did not get in");
        }
        require(run([&] { return settled(); }, 30'000'000), "the roster did not reach every member");
    }
    bool settled() {
        const auto h = host().lobby.status();
        for (unsigned k = 1; k < programs.size(); ++k) {
            const auto s = programs[k]->lobby.status();
            if (s.phase != LobbyPhase::open || s.members != h.members || s.revision != h.revision || s.input_delay != h.input_delay) return false;
        }
        return true;
    }
};

LobbyStart base(unsigned players) {
    LobbyStart start;
    start.prologue = "battle:" + std::to_string(players);
    return start;
}

void check_roster(Scene& scene, const std::string& label) {
    const unsigned members = static_cast<unsigned>(scene.programs.size());
    const auto h = scene.host().lobby.status();
    require(h.role == LobbyRole::host && h.phase == LobbyPhase::open && h.self == 0 && h.members == members, label + ": the host's roster is wrong");
    for (unsigned k = 1; k < members; ++k) {
        const auto s = scene.programs[k]->lobby.status();
        require(s.role == LobbyRole::member && s.self == k && s.members == members && s.host == scene.host().node.address(),
                label + ": member " + std::to_string(k) + " has index " + std::to_string(s.self) + " of " + std::to_string(s.members));
        require(s.member[0].address == scene.host().node.address(), label + ": a member does not list the host at the address it joined");
        for (unsigned j = 1; j < members; ++j)
            require(s.member[j].address == scene.programs[j]->node.address() && s.member[j].nonce == 1000 + j && h.member[j].address == s.member[j].address,
                    label + ": member " + std::to_string(k) + " lists member " + std::to_string(j) + " at " + to_text(s.member[j].address));
    }
}

// Everybody ends with the same session and its own place in it.
void check_started(Scene& scene, const std::string& label, std::uint8_t input_delay) {
    const unsigned members = static_cast<unsigned>(scene.programs.size());
    require(scene.run([&] {
        for (auto& program : scene.programs)
            if (program->lobby.status().phase != LobbyPhase::started) return false;
        return true;
    }, 30'000'000), label + ": not every member started");
    const LobbyStart hosts = scene.host().lobby.start_message();
    require(hosts.nonce != 0 && hosts.members == members && hosts.input_delay == input_delay && hosts.address[0] == Address{} &&
            hosts.prologue == "battle:" + std::to_string(members) && hosts.pin_aspect == "16:9" && hosts.pin_hud == "clamp16x9" && hosts.pin_split == "vertical" &&
            hosts.period_us == 33333 && hosts.window == 8 && hosts.hash_every == 30 && hosts.connect_timeout_ms == 30000,
            label + ": the host's session is not what was asked");
    for (unsigned port = 0; port < port_count; ++port)
        require(hosts.port_owner[port] == (port < members ? static_cast<std::int8_t>(port) : no_owner), label + ": the port map is wrong");
    for (unsigned k = 1; k < members; ++k) {
        require(hosts.address[k] == scene.programs[k]->node.address(), label + ": the session lists member " + std::to_string(k) + " at another address");
        const auto status = scene.programs[k]->lobby.status();
        LobbyStart theirs = scene.programs[k]->lobby.start_message();
        require(status.self == k && theirs.address[0] == scene.host().node.address(), label + ": member " + std::to_string(k) + " has the wrong place or host address");
        theirs.address[0] = Address{};
        require(theirs == hosts, label + ": member " + std::to_string(k) + " configures another session than the host");
    }
}

void members_and_links() {
    struct Profile { const char* name; double loss, duplicate; std::uint64_t delay_us, jitter_us; };
    const Profile profiles[] = {{"clean 5 ms", 0, 0, 5'000, 0}, {"30% loss, 10% dup, 5..65 ms", 0.30, 0.10, 5'000, 60'000}};
    for (const Profile& profile : profiles) {
        for (unsigned members = 2; members <= 4; ++members) {
            const std::string label = std::to_string(members) + " members, " + profile.name;
            Scene scene(members);
            scene.net.loss = profile.loss;
            scene.net.duplicate = profile.duplicate;
            scene.net.delay_us = profile.delay_us;
            scene.net.jitter_us = profile.jitter_us;
            scene.net.seed = 77 + members;
            scene.join_all();
            check_roster(scene, label);
            if (profile.loss == 0) { // the ping the host shows is the round trip: 2 x 5 ms, measured on a 10 ms poll
                require(scene.run([&] { return scene.host().lobby.status().member[members - 1].ping_ms != 0; }, 5'000'000), label + ": no ping");
                for (unsigned k = 1; k < members; ++k) {
                    const auto ping = scene.host().lobby.status().member[k].ping_ms;
                    require(ping >= 5 && ping <= 40, label + ": ping " + std::to_string(ping) + " ms on a 10 ms round trip");
                }
                require(scene.run([&] { return scene.programs[1]->lobby.status().member[members - 1].ping_ms == scene.host().lobby.status().member[members - 1].ping_ms; },
                                  5'000'000), label + ": the members do not see the host's ping");
            }
            scene.host().lobby.set_input_delay(3);
            require(scene.run([&] { return scene.settled() && scene.programs[members - 1]->lobby.status().input_delay == 3; }, 30'000'000), label + ": the input delay did not arrive");
            require(!scene.programs[1]->lobby.start(base(members)), label + ": a member could start");
            require(scene.host().lobby.start(base(members)), label + ": the host could not start");
            check_started(scene, label, 3);
            std::printf("lobby: %-44s roster and start agreed by all\n", label.c_str());
        }
    }
    // Alone, a host cannot start; a fifth player is told the lobby is full and changes nothing.
    Scene alone(1);
    require(!alone.host().lobby.start(base(2)), "a host alone could start");
    Scene full(4);
    full.join_all();
    Program& fifth = full.add();
    fifth.lobby.join(full.host().node.address());
    require(full.run([&] { return fifth.lobby.status().phase == LobbyPhase::closed; }, 5'000'000) && fifth.lobby.status().reason == LobbyReason::full,
            "a fifth player was not refused");
    require(full.host().lobby.status().members == 4, "a fifth player changed the roster");
}

void leaving() {
    // A member leaves: the others move up.
    Scene scene(4);
    scene.join_all();
    const auto before = scene.host().lobby.status().revision;
    scene.programs[1]->lobby.leave();
    require(scene.programs[1]->lobby.status().phase == LobbyPhase::closed && scene.programs[1]->lobby.status().reason == LobbyReason::left, "a member that left is not closed");
    require(scene.run([&] { return scene.host().lobby.status().members == 3 && scene.programs[3]->lobby.status().members == 3 && scene.programs[3]->lobby.status().self == 2; },
                      5'000'000), "the roster did not close the gap");
    const auto h = scene.host().lobby.status();
    require(h.revision != before && h.member[1].address == scene.programs[2]->node.address() && h.member[2].address == scene.programs[3]->node.address() &&
            scene.programs[2]->lobby.status().self == 1, "the members did not move up in order");
    // A member falls silent (both directions cut): the host drops it after the silence limit, and it notices too.
    scene.net.cut.insert({scene.programs[2]->node.address().host, scene.host().node.address().host});
    scene.net.cut.insert({scene.host().node.address().host, scene.programs[2]->node.address().host});
    const auto cut_at = scene.net.world.now;
    require(scene.run([&] { return scene.host().lobby.status().members == 2; }, 10'000'000), "a silent member was not dropped");
    const auto took = scene.net.world.now - cut_at;
    require(took > 4'500'000 && took < 6'000'000, "a silent member was dropped after " + std::to_string(took / 1000) + " ms");
    require(scene.run([&] { return scene.programs[2]->lobby.status().phase == LobbyPhase::closed; }, 10'000'000) &&
            scene.programs[2]->lobby.status().reason == LobbyReason::lost_host, "a member that lost the host does not say so");
    require(scene.programs[3]->lobby.status().self == 1 && scene.programs[3]->lobby.status().members == 2, "the last member did not move up");
    // The host closes the lobby: every member is told.
    scene.host().lobby.leave();
    require(scene.run([&] { return scene.programs[3]->lobby.status().phase == LobbyPhase::closed; }, 5'000'000) &&
            scene.programs[3]->lobby.status().reason == LobbyReason::host_cancelled && scene.host().lobby.status().reason == LobbyReason::left,
            "the host's cancel did not reach the member");
    // A joiner that is started again at the same address takes its old place.
    Scene again(3);
    again.join_all();
    again.programs[1] = std::make_unique<Program>(again.net, 2, 50001, 4242);
    again.programs[1]->lobby.join(again.host().node.address());
    require(again.run([&] { return again.host().lobby.status().member[1].nonce == 4242 && again.settled(); }, 10'000'000) && again.host().lobby.status().members == 3,
            "a restarted joiner did not take its place");
    // No host there: the joiner keeps asking and says how often.
    Scene nobody(1);
    Program& lonely = nobody.add();
    lonely.lobby.join(Address{(10u << 24) | 99, 7000});
    nobody.run([] { return false; }, 3'000'000);
    require(lonely.lobby.status().phase == LobbyPhase::joining && lonely.lobby.status().requests_sent >= 10 && lonely.lobby.status().requests_sent <= 14,
            "a joiner without a host sent " + std::to_string(lonely.lobby.status().requests_sent) + " requests in 3 s");
}

void starting() {
    // While the host starts and after, a newcomer is refused.
    Scene scene(2);
    scene.join_all();
    require(scene.host().lobby.start(base(2)), "the host could not start");
    Program& late = scene.add();
    late.lobby.join(scene.host().node.address());
    require(scene.run([&] { return late.lobby.status().phase == LobbyPhase::closed; }, 5'000'000) && late.lobby.status().reason == LobbyReason::already_started,
            "a late joiner was not refused");
    scene.programs.pop_back();
    check_started(scene, "2 members, a late third", 2);
    // A member that cannot be reached any more when the host starts: the host gives up after the start timeout and names it;
    // the member that did get the START has started (the session's own connect timeout is its way out).
    Scene lost(3);
    lost.join_all();
    lost.net.cut.insert({lost.host().node.address().host, lost.programs[2]->node.address().host});
    require(lost.host().lobby.start(base(3)), "the host could not start");
    const auto begin = lost.net.world.now;
    require(lost.run([&] { return lost.host().lobby.status().phase == LobbyPhase::closed; }, 10'000'000), "a start that cannot complete did not end");
    const auto h = lost.host().lobby.status();
    require(h.reason == LobbyReason::start_timeout && h.culprit == 2 && lost.net.world.now - begin > 4'500'000 && lost.net.world.now - begin < 6'000'000,
            "the host's start timeout is wrong: culprit " + std::to_string(h.culprit));
    require(lost.programs[1]->lobby.status().phase == LobbyPhase::started && lost.programs[2]->lobby.status().phase != LobbyPhase::started,
            "the members of a failed start are in the wrong phase");
    // A member leaves while the host starts: the start is given up at once.
    Scene quit(3);
    quit.join_all();
    quit.net.cut.insert({quit.host().node.address().host, quit.programs[1]->node.address().host}); // it never sees the START
    require(quit.host().lobby.start(base(3)), "the host could not start");
    quit.programs[1]->lobby.leave();
    require(quit.run([&] { return quit.host().lobby.status().phase == LobbyPhase::closed; }, 2'000'000) && quit.host().lobby.status().reason == LobbyReason::start_timeout &&
            quit.host().lobby.status().culprit == 1, "a member's leave during the start did not end it");
}

void hostile_input() {
    Scene scene(3);
    scene.join_all();
    const Address stranger{(10u << 24) | 200, 40000};
    const auto before_host = scene.host().lobby.status();
    const auto before_member = scene.programs[1]->lobby.status();
    // A valid JOIN and a valid ROSTER, taken from the wire.
    std::vector<std::uint8_t> join, roster;
    for (const auto& packet : scene.net.log) {
        if (packet.bytes.size() > 5 && packet.bytes[5] == 1 && packet.from == scene.programs[1]->node.address()) join = packet.bytes;
        if (packet.bytes.size() > 5 && packet.bytes[5] == 2 && packet.to == scene.programs[1]->node.address()) roster = packet.bytes;
    }
    require(!join.empty() && !roster.empty(), "no JOIN or ROSTER was seen on the wire");
    const auto to_host = [&](const Address& from, const std::vector<std::uint8_t>& bytes) { scene.net.send(from, scene.host().node.address(), bytes.data(), bytes.size()); };
    const auto to_member = [&](const Address& from, const std::vector<std::uint8_t>& bytes) { scene.net.send(from, scene.programs[1]->node.address(), bytes.data(), bytes.size()); };
    // Truncations of both, a byte too many (with a right checksum), a flipped bit, random bytes behind the magic, an oversized
    // datagram, a roster of five, a roster from somebody who is not the host, a START from a stranger.
    unsigned sent = 0;
    for (const auto* original : {&join, &roster}) {
        for (std::size_t size = 0; size < original->size(); ++size) {
            std::vector<std::uint8_t> cut(original->begin(), original->begin() + static_cast<std::ptrdiff_t>(size));
            to_host(scene.programs[1]->node.address(), cut);
            to_member(scene.host().node.address(), cut);
            if (cut.size() >= 10) { seal(cut); to_host(scene.programs[1]->node.address(), cut); to_member(scene.host().node.address(), cut); }
            sent += 2;
        }
        std::vector<std::uint8_t> longer = *original;
        longer.insert(longer.end() - 4, 0x55);
        seal(longer);
        to_host(scene.programs[1]->node.address(), longer);
        to_member(scene.host().node.address(), longer);
        std::vector<std::uint8_t> flipped = *original;
        flipped[8] ^= 0x10;
        to_host(scene.programs[1]->node.address(), flipped);
        to_member(scene.host().node.address(), flipped);
    }
    std::vector<std::uint8_t> five = roster;
    five[16] = 5; // the member count
    seal(five);
    to_member(scene.host().node.address(), five);
    std::uint64_t seed = 99;
    for (int i = 0; i < 300; ++i) {
        std::vector<std::uint8_t> noise{'S', 'K', '2', 'L', static_cast<std::uint8_t>(lobby_version), static_cast<std::uint8_t>(1 + i % 7)};
        const std::size_t length = static_cast<std::size_t>(i % 150);
        if (length == 11 && noise[5] == 1) continue; // that could be a well-formed JOIN: a join, not noise
        for (std::size_t n = 0; n < length; ++n) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; noise.push_back(static_cast<std::uint8_t>(seed >> 56)); }
        if (i % 2 == 0 && noise.size() >= 10) seal(noise); // half of them pass the checksum and must fail on their content
        to_host(i % 3 == 0 ? stranger : scene.programs[2]->node.address(), noise);
        to_member(i % 3 == 0 ? stranger : scene.host().node.address(), noise);
    }
    to_host(stranger, std::vector<std::uint8_t>(900, 0xAB));
    to_member(stranger, roster); // a valid roster, but not from the host
    to_member(scene.programs[2]->node.address(), roster);
    scene.run([] { return false; }, 2'000'000);
    const auto after_host = scene.host().lobby.status();
    const auto after_member = scene.programs[1]->lobby.status();
    require(after_host.phase == LobbyPhase::open && after_host.members == 3 && after_host.revision == before_host.revision && after_host.member[1].nonce == before_host.member[1].nonce &&
            after_host.member[2].nonce == before_host.member[2].nonce && after_host.member[2].address == before_host.member[2].address,
            "damaged datagrams changed the host's roster");
    require(after_member.phase == LobbyPhase::open && after_member.members == 3 && after_member.self == 1 && after_member.revision == before_member.revision,
            "damaged datagrams changed a member's roster");
    require(after_host.malformed > 100 && after_member.malformed > 100 && after_member.foreign >= 2, "the damaged datagrams were not counted: host " +
            std::to_string(after_host.malformed) + ", member " + std::to_string(after_member.malformed) + " malformed, member " + std::to_string(after_member.foreign) + " foreign");
    require(scene.settled(), "the lobby did not survive the damaged datagrams");
    (void)sent;

    // Another version. A host answers with a refusal the asker can read (a LEAVE with reason "version"), at most 8 a second;
    // a member that hears another version from its host closes and says which.
    std::vector<std::uint8_t> other = join;
    other[4] = 2; // the version before the games reported their builds (the lobby of the builds that shipped before this one)
    seal(other);
    scene.net.log.clear();
    for (unsigned n = 0; n < 50; ++n) to_host(Address{(10u << 24) | (100 + n), 40000}, other);
    scene.run([] { return false; }, 500'000);
    unsigned refusals = 0;
    for (const auto& packet : scene.net.log)
        if (packet.from == scene.host().node.address() && packet.bytes.size() == 15 && packet.bytes[5] == 3 && packet.bytes[10] == static_cast<std::uint8_t>(LobbyReason::version)) ++refusals;
    require(refusals == 8, "50 askers of another version got " + std::to_string(refusals) + " refusals in half a second (the limit is 8 a second)");
    require(scene.host().lobby.status().members == 3, "another version changed the roster");
    require(scene.host().lobby.status().other_versions == 50 && scene.host().lobby.status().their_version == 2 && scene.programs[1]->lobby.status().other_versions == 0,
            "the host does not know that 50 datagrams of lobby version 2 asked to join (it counted " + std::to_string(scene.host().lobby.status().other_versions) + ")");
    std::vector<std::uint8_t> future = roster;
    future[4] = 9;
    seal(future);
    to_member(scene.host().node.address(), future);
    require(scene.run([&] { return scene.programs[1]->lobby.status().phase == LobbyPhase::closed; }, 1'000'000) &&
            scene.programs[1]->lobby.status().reason == LobbyReason::version && scene.programs[1]->lobby.status().their_version == 9,
            "a member did not notice a host of another version");
}

void addresses() {
    Address a;
    require(parse_address_text("100.64.0.7", 7000, a) && a.host == ((100u << 24) | (64u << 16) | 7u) && a.port == 7000 && to_text(a) == "100.64.0.7:7000", "a plain address");
    require(parse_address_text("192.168.1.20:51234", 7000, a) && a.port == 51234 && to_text(a) == "192.168.1.20:51234", "an address with a port");
    for (const char* bad : {"", "100.64.0", "100.64.0.7.1", "100.64.0.256", "100.64.0.7:", "100.64.0.7:0", "100.64.0.7:65536", "100.64.0.7:70x", " 100.64.0.7", "100.64.0.7 ",
                            "host.example", "100..0.7", "1000.1.1.1", "100.64.0.7:123456", "a.b.c.d"})
        require(!parse_address_text(bad, 7000, a), std::string("'") + bad + "' was taken for an address");
    // What a player typed or pasted: blanks and line ends around the address are dropped, nothing else is forgiven.
    std::string trimmed;
    require(parse_typed_address("  100.64.0.7:7001 \r\n", 7000, a, &trimmed) && a.port == 7001 && a.host == ((100u << 24) | (64u << 16) | 7u) && trimmed == "100.64.0.7:7001",
            "a pasted address with blanks and a line end");
    require(parse_typed_address("\t100.64.0.7", 7000, a, &trimmed) && a.port == 7000 && trimmed == "100.64.0.7", "a typed address without a port");
    require(parse_typed_address("100.64.0.7:7002", 7000, a) && a.port == 7002, "a typed address, nothing to drop");
    for (const char* bad : {"", "   ", "\r\n", "100.64.0.7 :7000", "100.64. 0.7", "join 100.64.0.7", "100.64.0.7:7000 x"})
        require(!parse_typed_address(bad, 7000, a, &trimmed), std::string("typed '") + bad + "' was taken for an address");
    require(!parse_typed_address("   ", 7000, a, &trimmed) && trimmed.empty() && !parse_typed_address(" x ", 7000, a, &trimmed) && trimmed == "x", "the text without its blanks, parsed or not");

    // The host's own addresses: the first is the one its screen tells the other players.
    const auto ip = [](std::uint32_t a1, std::uint32_t a2, std::uint32_t a3, std::uint32_t a4) { return (a1 << 24) | (a2 << 16) | (a3 << 8) | a4; };
    using List = std::vector<std::uint32_t>;
    require(lobby_address_order({ip(192, 168, 1, 20), ip(172, 28, 0, 1), ip(127, 0, 0, 1), ip(100, 110, 153, 73), ip(100, 64, 0, 9), ip(192, 168, 1, 20)}, ip(192, 168, 1, 20)) ==
                List{ip(100, 64, 0, 9), ip(100, 110, 153, 73), ip(192, 168, 1, 20), ip(172, 28, 0, 1)},
            "Tailscale first, then the routed address, then the rest; no loopback, no duplicate");
    require(lobby_address_order({ip(172, 28, 0, 1), ip(192, 168, 1, 20), ip(10, 0, 0, 5)}, ip(192, 168, 1, 20)) == List{ip(192, 168, 1, 20), ip(10, 0, 0, 5), ip(172, 28, 0, 1)},
            "without Tailscale the routed address is first");
    require(lobby_address_order({ip(172, 28, 0, 1), ip(10, 0, 0, 5)}, 0) == List{ip(10, 0, 0, 5), ip(172, 28, 0, 1)}, "no route known: ascending");
    require(lobby_address_order({ip(172, 28, 0, 1), ip(10, 0, 0, 5)}, ip(8, 8, 8, 8)) == List{ip(10, 0, 0, 5), ip(172, 28, 0, 1)}, "a route that is not an address of this PC adds nothing");
    require(lobby_address_order({ip(127, 0, 0, 1)}, 0) == List{ip(127, 0, 0, 1)} && lobby_address_order({}, ip(10, 0, 0, 5)).empty(), "loopback only when it is all there is");
    require(is_tailscale(ip(100, 64, 0, 0)) && is_tailscale(ip(100, 127, 255, 255)) && !is_tailscale(ip(100, 128, 0, 0)) && !is_tailscale(ip(100, 63, 255, 255)), "the Tailscale range");
    require(std::string(lobby_reason_text(LobbyReason::full)) == "the lobby is full (4 players)" && std::string(lobby_reason_text(LobbyReason::none)).empty(), "reason texts");
}

// The automatic input delay (lobby_delay_auto): the host's lobby takes it from the round trips it measured, every member shows
// what the host shows, and the START carries the number.
void auto_delay() {
    static_assert(auto_input_delay(0, 33333) == 1 && auto_input_delay(46'000, 33333) == 1 && auto_input_delay(47'000, 33333) == 2 &&
                  auto_input_delay(63'200, 33333) == 2 && auto_input_delay(113'000, 33333) == 2 && auto_input_delay(114'000, 33333) == 3 &&
                  auto_input_delay(179'000, 33333) == 3 && auto_input_delay(181'000, 33333) == 4 && auto_input_delay(900'000, 33333) == 4 &&
                  auto_input_delay(20'000, 16667) == 2 && auto_input_delay(20'000, 0) == 1, "auto_input_delay");
    // The lobby is polled every millisecond here, as the frontend polls it (the other cases step by 10 ms, which a round trip shows).
    const auto fine = [](Scene& scene, const std::function<bool()>& done, std::uint64_t limit_us) {
        const std::uint64_t end = scene.net.world.now + limit_us;
        while (scene.net.world.now < end) {
            scene.net.world.now += 1'000;
            for (auto& program : scene.programs) program->lobby.poll();
            if (done()) return true;
        }
        return false;
    };
    const auto shown = [](Scene& scene, unsigned delay, bool automatic) {
        for (auto& program : scene.programs) {
            const auto s = program->lobby.status();
            if (s.input_delay != delay || s.input_delay_auto != automatic) return false;
        }
        return true;
    };
    // The round trip of a real session that was played with delay 1 and mispredicted four inputs in five: 63 ms. Auto says 2.
    {
        Scene scene(2, lobby_delay_auto);
        scene.net.delay_us = 31'600;
        scene.programs[1]->lobby.join(scene.host().node.address());
        require(fine(scene, [&] { return scene.host().lobby.status().members == 2; }, 5'000'000), "auto: the joiner did not get in");
        // Not measured yet: 2 at least, whatever the path is.
        require(scene.host().lobby.status().member[1].ping_ms == 0 && scene.host().lobby.status().input_delay == 2 && scene.host().lobby.status().input_delay_auto,
                "auto: a member whose round trip is not measured yet does not count as delay 2");
        require(fine(scene, [&] { return scene.host().lobby.status().member[1].ping_ms != 0; }, 5'000'000), "auto: no round trip was measured");
        fine(scene, [] { return false; }, 3'000'000);
        const auto ping = scene.host().lobby.status().member[1].ping_ms;
        require(ping >= 63 && ping <= 67, "auto: a 63.2 ms round trip was measured as " + std::to_string(ping) + " ms");
        require(shown(scene, 2, true), "auto: a 63 ms round trip did not give delay 2 on the host and the member");
        // The host may still choose a number, and go back.
        scene.host().lobby.set_input_delay(4);
        require(fine(scene, [&] { return shown(scene, 4, false); }, 2'000'000), "auto: the host's own number did not reach the member");
        scene.host().lobby.set_input_delay(lobby_delay_auto);
        require(fine(scene, [&] { return shown(scene, 2, true); }, 2'000'000), "auto: going back to auto did not reach the member");
        require(scene.host().lobby.start(base(2)), "auto: the host could not start");
        check_started(scene, "auto, 63 ms", 2);
        require(scene.host().lobby.status().input_delay == 2 && scene.programs[1]->lobby.status().input_delay == 2, "auto: the started lobby shows another delay");
    }
    // A short path: 1.
    {
        Scene scene(2, lobby_delay_auto);
        scene.net.delay_us = 8'000;
        scene.programs[1]->lobby.join(scene.host().node.address());
        require(fine(scene, [&] { return scene.host().lobby.status().member[1].ping_ms != 0; }, 5'000'000), "auto: no round trip was measured on the short path");
        fine(scene, [] { return false; }, 3'000'000);
        require(shown(scene, 1, true), "auto: a 16 ms round trip did not give delay 1");
        require(scene.host().lobby.start(base(2)), "auto: the host could not start");
        check_started(scene, "auto, 16 ms", 1);
    }
    // Three players, one of them far away: the slowest round trip decides (126 ms: 3), and when that player leaves the delay
    // follows (10 ms: 1). A path that is slow for a second counts, and for about a second after it is fast again.
    {
        Scene scene(3, lobby_delay_auto);
        scene.net.far[scene.programs[2]->node.address().host] = 58'000;
        for (unsigned k = 1; k < 3; ++k) scene.programs[k]->lobby.join(scene.host().node.address());
        require(fine(scene, [&] { const auto s = scene.host().lobby.status(); return s.members == 3 && s.member[1].ping_ms != 0 && s.member[2].ping_ms != 0; }, 8'000'000),
                "auto: three members were not measured");
        fine(scene, [] { return false; }, 3'000'000);
        const auto h = scene.host().lobby.status();
        require(h.member[1].ping_ms <= 14 && h.member[2].ping_ms >= 126 && h.member[2].ping_ms <= 130, "auto: the round trips were measured as " +
                std::to_string(h.member[1].ping_ms) + " and " + std::to_string(h.member[2].ping_ms) + " ms");
        require(shown(scene, 3, true), "auto: the slowest of two round trips (126 ms) did not give delay 3");
        scene.programs[2]->lobby.leave();
        require(fine(scene, [&] { return scene.host().lobby.status().members == 2; }, 3'000'000), "auto: the far member did not leave");
        scene.programs.pop_back();
        require(fine(scene, [&] { return shown(scene, 1, true); }, 3'000'000), "auto: the delay did not follow when the far member left");
        scene.net.delay_us = 45'000; // the path gets slow (95 ms: 2): it counts when half of the last eight answers say so ...
        require(fine(scene, [&] { return shown(scene, 2, true); }, 3'000'000), "auto: a slower path did not raise the delay");
        scene.net.delay_us = 5'000;  // ... and is fast again: the delay stays while the slow answers are half of the last eight
        fine(scene, [] { return false; }, 500'000);
        require(shown(scene, 2, true), "auto: one slow second was forgotten at once");
        require(fine(scene, [&] { return shown(scene, 1, true); }, 4'000'000), "auto: the delay did not come back down");
    }
    // Late answers in bursts: every 2.75 s the path is slow for 0.4 s (95 ms there and back instead of 10), eight times, so
    // that two or three late answers land on every place among the last eight in turn. The delay never moves from 1: it is
    // the median of the last eight that counts, wherever in them the late ones are.
    {
        Scene scene(2, lobby_delay_auto);
        scene.net.delay_us = 5'000;
        scene.programs[1]->lobby.join(scene.host().node.address());
        require(fine(scene, [&] { return scene.host().lobby.status().member[1].ping_ms != 0; }, 5'000'000), "auto, bursts: no round trip was measured");
        fine(scene, [] { return false; }, 3'000'000);
        unsigned late = 0, raised = 0;
        std::uint16_t before = 0;
        const auto watch = [&] {
            const auto h = scene.host().lobby.status();
            if (h.member[1].ping_ms >= 50 && before < 50) ++late; // one more answer that came late
            before = h.member[1].ping_ms;
            raised += h.input_delay != 1 ? 1u : 0u;
            return false;
        };
        for (unsigned cycle = 0; cycle < 8; ++cycle) {
            scene.net.delay_us = 45'000;
            fine(scene, watch, 400'000);
            scene.net.delay_us = 5'000;
            fine(scene, watch, 2'350'000);
        }
        require(late >= 8, "auto, bursts: the scene is not the one meant: only " + std::to_string(late) + " bursts of late answers were measured");
        require(raised == 0, "auto, bursts: a few late answers among the last eight raised the delay (" + std::to_string(late) + " bursts of late answers)");
    }
    // Games that hitch. Four games in a room of a relay server, no pair direct, 10 ms there and back for everybody (the case
    // of a run on one PC that came out with delay 4). Two of the games have only just started when they join: their main loop
    // stands still for 200 ms, twice, in their first second (each time while a roster of the host is on its way), the roster
    // waits unread, and the host measures those answers as 100 ms and more. The host starts the instant the last pair is decided, two seconds after they joined, so
    // those answers are among the last eight of both. The delay is the path's (1): what counts of the last eight round trips
    // is their median, not the largest, and a pair through the relay is not the sum of two late answers.
    {
        struct Reset { ~Reset() { scene_room = false; scene_block = {}; } } reset;
        scene_room = true;
        scene_block.fill(0x0F); // nobody answers anybody's probes: every pair goes through the server
        Scene scene(4, lobby_delay_auto);
        scene.net.delay_us = 5'000;
        std::array<std::uint64_t, 4> joined{};  // when each program asked to join
        std::array<std::uint16_t, 4> largest{}; // the largest single round trip the host showed for each member
        const auto run = [&](std::uint64_t limit_us, const std::function<bool()>& done) {
            const std::uint64_t end = scene.net.world.now + limit_us;
            while (scene.net.world.now < end) {
                scene.net.world.now += 1'000;
                for (unsigned k = 0; k < scene.programs.size(); ++k) {
                    const std::uint64_t age = joined[k] == 0 ? 0 : scene.net.world.now - joined[k];
                    if (k >= 2 && ((age >= 225'000 && age < 425'000) || (age >= 650'000 && age < 850'000))) continue; // it stands still
                    scene.programs[k]->lobby.poll();
                }
                const auto h = scene.host().lobby.status();
                for (unsigned k = 1; k < h.members; ++k) largest[k] = std::max(largest[k], h.member[k].ping_ms);
                if (done()) return true;
            }
            return false;
        };
        const auto decided = [&] {
            const auto h = scene.host().lobby.status();
            if (h.members != 4) return false;
            for (unsigned a = 0; a < 4; ++a)
                for (unsigned b = a + 1; b < 4; ++b)
                    if (h.pair[a][b].path == LobbyPath::checking) return false;
            return true;
        };
        scene.programs[1]->lobby.join(scene.host().node.address());
        joined[1] = scene.net.world.now;
        require(run(3'000'000, [&] { return scene.host().lobby.status().members == 2; }), "auto, hitches: the first joiner did not get in");
        run(1'500'000, [] { return false; });
        for (unsigned k = 2; k < 4; ++k) {
            scene.programs[k]->lobby.join(scene.host().node.address());
            joined[k] = scene.net.world.now;
        }
        const std::uint64_t asked = scene.net.world.now;
        require(run(6'000'000, decided), "auto, hitches: the pairs were not decided");
        const auto h = scene.host().lobby.status();
        const std::string seen = "largest answers " + std::to_string(largest[1]) + ", " + std::to_string(largest[2]) + ", " + std::to_string(largest[3]) + " ms, the delay goes by " +
                                 std::to_string(h.worst_ping_ms) + " ms, " + std::to_string((scene.net.world.now - asked) / 1000) + " ms after the two joined";
        require(largest[1] <= 14 && largest[2] >= 100 && largest[3] >= 100 && scene.net.world.now - asked < 2'300'000,
                "auto, hitches: the scene is not the one meant (two members with late answers, a start two seconds after they joined): " + seen);
        require(h.input_delay == 1 && h.worst_ping_ms <= 30, "auto, hitches: two games that hitched while they joined set the delay to " + std::to_string(h.input_delay) + " (" + seen + ")");
        require(scene.host().lobby.start(base(4)) && scene.host().lobby.start_message().input_delay == 1 && scene.host().lobby.start_message().routes.any(),
                "auto, hitches: the start does not carry delay 1");
    }
    std::puts("lobby, automatic input delay: 63 ms round trip -> 2, 16 ms -> 1, the slowest of three (126 ms) -> 3, follows a member that leaves and a path that changes; "
              "two games that hitch while they join do not raise it");
}

// ---- who reaches whom: the members probe each other, the host decides per pair, START carries the routes -------------------
bool fine_run(Scene& scene, const std::function<bool()>& done, std::uint64_t limit_us) { // polled every millisecond, as the frontend does
    const std::uint64_t end = scene.net.world.now + limit_us;
    while (scene.net.world.now < end) {
        scene.net.world.now += 1'000;
        for (auto& program : scene.programs) program->lobby.poll();
        if (done()) return true;
    }
    return false;
}
void cut(Scene& scene, unsigned from, unsigned to) { scene.net.cut.insert({scene.programs[from]->node.address().host, scene.programs[to]->node.address().host}); }
void cut_both(Scene& scene, unsigned a, unsigned b) { cut(scene, a, b); cut(scene, b, a); }
void join_fine(Scene& scene) {
    const unsigned members = static_cast<unsigned>(scene.programs.size());
    for (unsigned k = 1; k < members; ++k) {
        scene.programs[k]->lobby.join(scene.host().node.address());
        require(fine_run(scene, [&] { return scene.host().lobby.status().members == k + 1; }, 10'000'000), "paths: joiner " + std::to_string(k) + " did not get in");
    }
}
// Every program of the lobby shows the pair (a, b) on this path.
bool all_see(Scene& scene, unsigned a, unsigned b, LobbyPath path) {
    for (auto& program : scene.programs) {
        const auto s = program->lobby.status();
        if (s.pair[a][b].path != path || s.pair[b][a].path != path) return false;
    }
    return true;
}
std::string routes_text(Scene& scene) { return to_text(scene.host().lobby.start_message().routes, scene.host().lobby.start_message().members); }

void paths() {
    const auto never = [] { return false; };
    // Three players who all reach each other: the pair of members is direct, with its own round trip, and nothing is relayed.
    {
        Scene scene(3, lobby_delay_auto);
        scene.net.far[scene.programs[2]->node.address().host] = 20'000;
        join_fine(scene);
        require(scene.host().lobby.status().pair[1][2].path == LobbyPath::checking, "paths: a pair was known before any probe was answered");
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::direct); }, 5'000'000), "paths: two members that reach each other were not found direct");
        fine_run(scene, never, 3'000'000);
        const auto h = scene.host().lobby.status();
        const auto m1 = scene.programs[1]->lobby.status(), m2 = scene.programs[2]->lobby.status();
        // 1 <-> 2: 5 + 20 ms each way. Host <-> 2 the same; host <-> 1: 5 ms each way.
        require(h.pair[1][2].ping_ms >= 50 && h.pair[1][2].ping_ms <= 54 && h.pair[2][1] == h.pair[1][2], "paths: a 50 ms pair was measured as " + std::to_string(h.pair[1][2].ping_ms) + " ms");
        require(h.pair[0][2].path == LobbyPath::direct && h.pair[0][2].ping_ms == h.member[2].ping_ms && h.pair[1][0].ping_ms == h.member[1].ping_ms, "paths: the host's own pairs");
        require(m1.reach[2].path == LobbyPath::direct && m2.reach[1].path == LobbyPath::direct && m1.probes_answered > 4 && m2.probes_answered > 4 &&
                    m1.pair[1][2].path == LobbyPath::direct && m2.pair[1][2].ping_ms >= 50 && m2.pair[1][2].ping_ms <= 54,
                "paths: the members do not show what they found");
        require(h.worst_ping_ms >= 50 && h.worst_ping_ms <= 54 && h.input_delay == 2, "paths: the worst round trip of a lobby with a 50 ms pair is " + std::to_string(h.worst_ping_ms));
        require(scene.host().lobby.start(base(3)), "paths: the host could not start");
        check_started(scene, "paths, all direct", 2);
        require(!scene.host().lobby.start_message().routes.any() && routes_text(scene) == "-", "paths: a direct pair was relayed");
    }
    // 1 and 2 have no path to each other. For two seconds nobody knows; then both say so, the host carries the pair, every
    // screen shows it with the round trip through the host, and the START says it to everybody.
    {
        Scene scene(3, lobby_delay_auto);
        cut_both(scene, 1, 2);
        join_fine(scene);
        const std::uint64_t joined = scene.net.world.now;
        require(scene.host().lobby.status().pair[1][2].path == LobbyPath::checking, "paths: a pair was decided at once");
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::via_host); }, 6'000'000), "paths: two members without a path were not found");
        require(scene.net.world.now - joined > 1'500'000, "paths: no path was concluded after " + std::to_string((scene.net.world.now - joined) / 1000) + " ms");
        fine_run(scene, never, 1'000'000);
        const auto h = scene.host().lobby.status();
        const auto m1 = scene.programs[1]->lobby.status(), m2 = scene.programs[2]->lobby.status();
        require(h.pair[1][2].ping_ms == h.member[1].ping_ms + h.member[2].ping_ms && h.pair[1][2].ping_ms >= 20 && h.pair[1][2].ping_ms <= 28,
                "paths: the round trip through the host is shown as " + std::to_string(h.pair[1][2].ping_ms) + " ms");
        require(m1.reach[2].path == LobbyPath::via_host && m2.reach[1].path == LobbyPath::via_host && m1.probes_sent > 4 && m1.probes_answered == 0 && m2.probes_answered == 0,
                "paths: a member got an answer over a path that does not exist");
        require(scene.host().lobby.start(base(3)), "paths: the host could not start");
        check_started(scene, "paths, 1<->2 cut", 1);
        require(routes_text(scene) == "1-2", "paths: the routes of a lobby with one cut pair are " + routes_text(scene));
    }
    // One direction only: what 1 sends does not reach 2. A probe needs its answer, so neither side finds a path.
    {
        Scene scene(3);
        cut(scene, 1, 2);
        join_fine(scene);
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::via_host); }, 6'000'000), "paths: a one-way path was not found out");
        require(scene.programs[1]->lobby.status().reach[2].path == LobbyPath::via_host && scene.programs[2]->lobby.status().reach[1].path == LobbyPath::via_host,
                "paths: one side of a one-way path says direct");
        require(scene.host().lobby.start(base(3)), "paths: the host could not start");
        check_started(scene, "paths, 1->2 cut", 2);
        require(routes_text(scene) == "1-2", "paths: a one-way pair was not relayed");
    }
    // The host's rule, with what the members say taken apart: the pair is direct only when BOTH say so. Member 2's JOIN is
    // rewritten to say "no path to 1" while member 1 goes on saying "direct".
    {
        Scene scene(3);
        join_fine(scene);
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::direct); }, 5'000'000), "paths: not direct");
        std::vector<std::uint8_t> join;
        for (const auto& packet : scene.net.log)
            if (packet.bytes.size() > 5 && packet.bytes[5] == 1 && packet.from == scene.programs[2]->node.address()) join = packet.bytes;
        // header 6, nonce 4, stamp 4, hold 2, found 1, then { nonce 4, path 1, ping 2 }, then build 8, platform 1, override 1
        require(join.size() == 6 + 11 + 7 + 10 + 4 && join[16] == 1 && join[21] == static_cast<std::uint8_t>(LobbyPath::direct), "paths: a member's JOIN does not look as expected");
        join[21] = static_cast<std::uint8_t>(LobbyPath::via_host);
        seal(join);
        scene.net.send(scene.programs[2]->node.address(), scene.host().node.address(), join.data(), join.size());
        const auto only_host = [&] { // member 2 says nothing more
            for (unsigned step = 0; step < 20; ++step) {
                scene.net.world.now += 1'000;
                scene.host().lobby.poll();
                scene.programs[1]->lobby.poll();
            }
        };
        only_host();
        require(scene.host().lobby.status().pair[1][2].path == LobbyPath::via_host && scene.programs[1]->lobby.status().pair[1][2].path == LobbyPath::via_host,
                "paths: a pair that one member cannot use stayed direct");
        require(scene.host().lobby.start(base(3)) && to_text(scene.host().lobby.start_message().routes, 3) == "1-2", "paths: such a pair was not relayed at the start");
    }
    // Four players. Player 4 (member 3) reaches only the host; the others reach each other.
    {
        Scene scene(4);
        cut_both(scene, 1, 3);
        cut_both(scene, 2, 3);
        join_fine(scene);
        require(fine_run(scene, [&] { return all_see(scene, 1, 3, LobbyPath::via_host) && all_see(scene, 2, 3, LobbyPath::via_host) && all_see(scene, 1, 2, LobbyPath::direct); },
                         8'000'000), "paths: 4 players, one behind the host: not found");
        require(scene.host().lobby.start(base(4)), "paths: the host could not start");
        check_started(scene, "paths, 3 reaches only the host", 2);
        require(routes_text(scene) == "1-3,2-3", "paths: the routes are " + routes_text(scene));
    }
    // Four players who reach nobody but the host: a pure star.
    {
        Scene scene(4);
        cut_both(scene, 1, 2);
        cut_both(scene, 1, 3);
        cut_both(scene, 2, 3);
        join_fine(scene);
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::via_host) && all_see(scene, 1, 3, LobbyPath::via_host) && all_see(scene, 2, 3, LobbyPath::via_host); },
                         8'000'000), "paths: a pure star was not found");
        require(scene.host().lobby.start(base(4)), "paths: the host could not start");
        check_started(scene, "paths, a pure star", 2);
        require(routes_text(scene) == "1-2,1-3,2-3", "paths: the routes of a pure star are " + routes_text(scene));
    }
    // The host starts before the members know: a pair that is still being checked goes through the host, which always works.
    {
        Scene scene(3);
        scene.net.far[scene.programs[1]->node.address().host] = 300'000; // the answers to the probes take 1.2 s and more
        scene.net.far[scene.programs[2]->node.address().host] = 300'000;
        join_fine(scene);
        require(scene.host().lobby.status().pair[1][2].path == LobbyPath::checking && scene.host().lobby.start(base(3)), "paths: the host could not start at once");
        check_started(scene, "paths, started while checking", 2);
        require(routes_text(scene) == "1-2", "paths: a pair that was still being checked was not relayed");
    }
    // A path that goes away and comes back, while the lobby is open.
    {
        Scene scene(3);
        join_fine(scene);
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::direct); }, 5'000'000), "paths: not direct at first");
        cut_both(scene, 1, 2);
        const std::uint64_t from = scene.net.world.now;
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::via_host); }, 6'000'000), "paths: a path that went away was not noticed");
        require(scene.net.world.now - from > 1'500'000 && scene.net.world.now - from < 3'500'000, "paths: it took " + std::to_string((scene.net.world.now - from) / 1000) + " ms to notice");
        scene.net.cut.clear();
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::direct); }, 2'000'000), "paths: a path that came back was not used again");
    }
    // Probes are answered inside the lobby only: not to a stranger who knows every nonce, not to a member's address under another
    // nonce, not by the host.
    {
        Scene scene(3);
        join_fine(scene);
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::direct); }, 5'000'000), "paths: not direct");
        std::vector<std::uint8_t> probe;
        for (const auto& packet : scene.net.log)
            if (packet.bytes.size() > 5 && packet.bytes[5] == 6 && packet.from == scene.programs[1]->node.address() && packet.to == scene.programs[2]->node.address()) probe = packet.bytes;
        require(probe.size() == 6 + 16 + 4, "paths: no PROBE was seen on the wire");
        const Address stranger{(10u << 24) | 200, 40000};
        const auto quiet = [&](unsigned ms) { // member 1 says nothing more: what is on the wire now is from the test
            for (unsigned step = 0; step < ms; ++step) {
                scene.net.world.now += 1'000;
                scene.programs[2]->lobby.poll();
                scene.host().lobby.poll();
            }
        };
        quiet(30); // member 1's last probe is answered
        const auto foreign_before = scene.programs[2]->lobby.status().foreign;
        scene.net.log.clear();
        scene.net.send(stranger, scene.programs[2]->node.address(), probe.data(), probe.size());                      // the right probe from the wrong address
        std::vector<std::uint8_t> renamed = probe;
        renamed[10] ^= 0x01;                                                                                          // the right address under another nonce
        seal(renamed);
        scene.net.send(scene.programs[1]->node.address(), scene.programs[2]->node.address(), renamed.data(), renamed.size());
        scene.net.send(scene.programs[1]->node.address(), scene.host().node.address(), probe.data(), probe.size()); // to the host
        quiet(30);
        unsigned answers = 0;
        for (const auto& packet : scene.net.log)
            if (packet.bytes.size() > 5 && packet.bytes[5] == 7) ++answers;
        require(answers == 0 && scene.programs[2]->lobby.status().foreign == foreign_before + 2, "paths: a probe from outside the roster was answered or not counted");
    }
    // The automatic delay goes by the worst pair. Both members 80 ms from the host (delay 2), 150 ms from each other (delay 3);
    // when that path goes away, the way through the host is 160 ms (delay 3). The host alone would have said 2.
    {
        Scene scene(3, lobby_delay_auto);
        scene.net.far[scene.programs[1]->node.address().host] = 35'000;
        scene.net.far[scene.programs[2]->node.address().host] = 35'000;
        join_fine(scene);
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::direct); }, 5'000'000), "paths: not direct");
        fine_run(scene, never, 3'000'000);
        auto h = scene.host().lobby.status();
        require(h.member[1].ping_ms >= 80 && h.member[1].ping_ms <= 84 && h.pair[1][2].ping_ms >= 150 && h.pair[1][2].ping_ms <= 154 && h.worst_ping_ms == h.pair[1][2].ping_ms,
                "paths: round trips " + std::to_string(h.member[1].ping_ms) + " and " + std::to_string(h.pair[1][2].ping_ms) + " ms");
        require(h.input_delay == 3 && scene.programs[1]->lobby.status().input_delay == 3 && scene.programs[2]->lobby.status().worst_ping_ms >= 150,
                "paths: a 150 ms pair of members did not give delay 3 on every screen");
        cut_both(scene, 1, 2);
        require(fine_run(scene, [&] { return all_see(scene, 1, 2, LobbyPath::via_host); }, 6'000'000), "paths: the cut was not noticed");
        fine_run(scene, never, 3'000'000);
        h = scene.host().lobby.status();
        require(h.pair[1][2].ping_ms >= 160 && h.pair[1][2].ping_ms <= 168 && h.input_delay == 3, "paths: through the host " + std::to_string(h.pair[1][2].ping_ms) + " ms, delay " +
                std::to_string(h.input_delay));
        require(scene.host().lobby.start(base(3)), "paths: the host could not start");
        check_started(scene, "paths, delay from the worst pair", 3);
    }
    static_assert(covered_round_trip_us(4, 33333) == 246'664 && covered_round_trip_us(12, 33333) == 779'992 && covered_round_trip_us(0, 33333) == 0, "covered_round_trip_us");
    std::puts("lobby, paths: direct pairs measured, cut and one-way pairs relayed after 2 s, both members must agree, a pure star, a start while checking, "
              "a path that changes, probes only inside the roster, the delay from the worst pair");
}

// A lobby in a room of a relay server (LobbyConfig::room). The room's link is not here (tests/net/room_tests.cpp has it):
// the programs talk over the plain test network, which is what a room looks like to a lobby. What differs from a direct
// lobby is tested: every pair is probed, the host's too; the roster and the routes carry pairs with the host; the round
// trip of two members through the server leaves out the host's own leg; the two kinds of lobby refuse each other.
void room_mode() {
    const auto never = [] { return false; };
    struct Reset { ~Reset() { scene_room = false; scene_block = {}; } } reset;
    scene_room = true;
    // Three programs that all reach each other: every pair is found direct, the host's pairs by its own probes.
    {
        Scene scene(3, lobby_delay_auto);
        scene.net.far[scene.programs[2]->node.address().host] = 20'000;
        join_fine(scene);
        require(scene.host().lobby.status().pair[0][1].path == LobbyPath::checking, "room: a host pair was known before any probe was answered");
        require(fine_run(scene, [&] { return all_see(scene, 0, 1, LobbyPath::direct) && all_see(scene, 0, 2, LobbyPath::direct) && all_see(scene, 1, 2, LobbyPath::direct); }, 6'000'000),
                "room: three programs that reach each other were not all found direct");
        fine_run(scene, never, 3'000'000);
        const auto h = scene.host().lobby.status();
        const auto m1 = scene.programs[1]->lobby.status(), m2 = scene.programs[2]->lobby.status();
        require(h.reach[1].path == LobbyPath::direct && h.reach[2].path == LobbyPath::direct && h.probes_answered > 8, "room: the host's own probes found nothing");
        require(m1.reach[0].path == LobbyPath::direct && m2.reach[0].path == LobbyPath::direct && m1.reach[2].path == LobbyPath::direct, "room: the members' probes of the host");
        require(h.pair[0][1].ping_ms >= 10 && h.pair[0][1].ping_ms <= 14 && h.pair[0][2].ping_ms >= 50 && h.pair[0][2].ping_ms <= 54 && h.pair[1][2].ping_ms >= 50 && h.pair[1][2].ping_ms <= 54,
                "room: the round trips of direct pairs are " + std::to_string(h.pair[0][1].ping_ms) + ", " + std::to_string(h.pair[0][2].ping_ms) + ", " + std::to_string(h.pair[1][2].ping_ms));
        require(m1.pair[0][2] == h.pair[0][2] && m2.pair[0][1] == h.pair[0][1] && m2.pair[1][2] == h.pair[1][2], "room: the members do not show the host's table");
        require(scene.host().lobby.start(base(3)), "room: the start was refused");
        require(fine_run(scene, [&] { return scene.programs[1]->lobby.status().phase == LobbyPhase::started && scene.programs[2]->lobby.status().phase == LobbyPhase::started &&
                                             scene.host().lobby.status().phase == LobbyPhase::started; }, 5'000'000), "room: the start did not reach everybody");
        require(routes_text(scene) == "-", "room: nothing is relayed when every pair is direct, not " + routes_text(scene));
    }
    // The host cannot reach member 1 directly (its probes are blocked on one side only): that pair goes through the server,
    // and both must agree, so one side is enough. The other pairs stay direct. START carries a route with endpoint 0.
    {
        scene_block = {};
        scene_block[0] = 1u << 1; // the host neither probes member 1 nor answers it
        Scene scene(3, 2);
        join_fine(scene);
        require(fine_run(scene, [&] { return all_see(scene, 0, 1, LobbyPath::via_host) && all_see(scene, 0, 2, LobbyPath::direct) && all_see(scene, 1, 2, LobbyPath::direct); }, 8'000'000),
                "room: a blocked host pair was not found to need the server");
        const auto h = scene.host().lobby.status();
        require(h.pair[0][1].ping_ms == h.member[1].ping_ms && h.pair[0][1].ping_ms >= 10, "room: a host pair through the server shows the host's round trip to that member");
        require(scene.host().lobby.start(base(3)), "room: the start with a relayed host pair was refused");
        require(fine_run(scene, [&] { return scene.programs[1]->lobby.status().phase == LobbyPhase::started && scene.programs[2]->lobby.status().phase == LobbyPhase::started; }, 5'000'000),
                "room: a start with a route through endpoint 0 did not reach the members");
        require(routes_text(scene) == "0-1", "room: the routes are " + routes_text(scene));
        const auto& got = scene.programs[2]->lobby.start_message();
        require(got.routes == scene.host().lobby.start_message().routes && got.routes.relayed(0, 1) && !got.routes.relayed(0, 2) && valid_routes(got.routes, 3, true) && !valid_routes(got.routes, 3),
                "room: a member's START does not carry the host's routes");
        scene_block = {};
    }
    // Nobody reaches anybody (every probe blocked): everything goes through the server. Two members through the server: the
    // sum of their round trips to the host less twice the host's own leg, which neither of them travels.
    {
        scene_block = {};
        scene_block[0] = 0b0110; scene_block[1] = 0b0101; scene_block[2] = 0b0011;
        Scene scene(3, lobby_delay_auto);
        scene.net.far[scene.programs[1]->node.address().host] = 10'000; // host <-> 1: 15 ms each way; host <-> 2: 5 ms
        join_fine(scene);
        require(fine_run(scene, [&] { return all_see(scene, 0, 1, LobbyPath::via_host) && all_see(scene, 0, 2, LobbyPath::via_host) && all_see(scene, 1, 2, LobbyPath::via_host); }, 8'000'000),
                "room: with every probe blocked not every pair went to the server");
        fine_run(scene, never, 2'000'000);
        const auto before = scene.host().lobby.status();
        require(before.pair[1][2].ping_ms >= 40 && before.pair[1][2].ping_ms <= 44, "room: two members through the server without a known leg: " + std::to_string(before.pair[1][2].ping_ms) + " ms");
        scene.host().lobby.set_relay_leg_ms(4);
        fine_run(scene, never, 1'000'000);
        const auto after = scene.host().lobby.status();
        // (Round trips are sampled to the millisecond, so the two readings may differ by one or two besides the 8.)
        require(after.pair[1][2].ping_ms + 6 <= before.pair[1][2].ping_ms && after.pair[1][2].ping_ms + 10 >= before.pair[1][2].ping_ms && after.pair[1][2].ping_ms >= 30,
                "room: the host's own leg was not taken out of a pair through the server: " + std::to_string(before.pair[1][2].ping_ms) + " -> " + std::to_string(after.pair[1][2].ping_ms) + " ms");
        require(after.pair[0][1].ping_ms >= 30 && after.pair[0][1].ping_ms <= 34 && after.worst_ping_ms >= 30 && after.worst_ping_ms <= 42,
                "room: the worst pair of a lobby that is all through the server is " + std::to_string(after.worst_ping_ms) + " ms");
        require(scene.host().lobby.start(base(3)), "room: the start of a lobby that is all through the server was refused");
        require(fine_run(scene, [&] { return scene.programs[1]->lobby.status().phase == LobbyPhase::started && scene.programs[2]->lobby.status().phase == LobbyPhase::started; }, 5'000'000),
                "room: the start did not reach the members");
        require(routes_text(scene) == "0-1,0-2,1-2", "room: the routes of a lobby without any direct pair are " + routes_text(scene));
        scene_block = {};
    }
    // A pair that is still being checked when the host starts goes through the server (two players, started at once).
    {
        Scene scene(2, 2);
        join_fine(scene);
        require(scene.host().lobby.status().pair[0][1].path == LobbyPath::checking, "room: two players were direct before a probe came back");
        require(scene.host().lobby.start(base(2)), "room: an early start was refused");
        require(fine_run(scene, [&] { return scene.programs[1]->lobby.status().phase == LobbyPhase::started; }, 5'000'000), "room: the early start did not arrive");
        require(routes_text(scene) == "0-1", "room: an unchecked pair must go through the server, the routes are " + routes_text(scene));
    }
    // A lobby in a room and a direct lobby are different versions to each other, both ways.
    {
        Scene scene(1, 2); // a room host
        scene_room = false;
        Program& direct = scene.add();
        direct.lobby.join(scene.host().node.address());
        require(scene.run([&] { return direct.lobby.status().phase == LobbyPhase::closed; }, 5'000'000) && direct.lobby.status().reason == LobbyReason::version &&
                    direct.lobby.status().their_version == lobby_room_version && scene.host().lobby.status().members == 1,
                "room: a direct joiner was not refused by a room host as another version");
        Scene plain(1, 2); // a direct host
        scene_room = true;
        Program& roomer = plain.add();
        roomer.lobby.join(plain.host().node.address());
        require(plain.run([&] { return roomer.lobby.status().phase == LobbyPhase::closed; }, 5'000'000) && roomer.lobby.status().reason == LobbyReason::version &&
                    roomer.lobby.status().their_version == lobby_version && plain.host().lobby.status().members == 1,
                "room: a room joiner was not refused by a direct host as another version");
    }
    std::puts("lobby, room mode: every pair probed (the host's too), a blocked pair and an unchecked pair through the server, routes with endpoint 0, "
              "two members through the server without the host's leg, room and direct lobbies refuse each other");
}

// The builds (wire version 3, 4 in a room): every member says which build it is, the roster shows it to everybody, and the
// host's START says "any build" exactly when a member's build is not the host's. The lobby believes what it is told: what a
// program really is, the session's identity exchange compares (tests/hardening/net_session.cpp, case 8).
void builds() {
    const auto never = [] { return false; };
    struct Reset { ~Reset() { scene_room = false; scene_build = {}; } } reset;
    const std::uint64_t a = lobby_build_of("build 1111aaaa 2.0.2"), b = lobby_build_of("build 2222bbbb 2.0.2");
    require(a != b && a == lobby_build_of("build 1111aaaa 2.0.2") && lobby_build_of("") == 0xCBF29CE484222325ull && lobby_build_of("a") == 0xAF63DC4C8601EC8Cull,
            "builds: the digest is not FNV-1a of the executable item");
    require(std::string(lobby_platform_text(lobby_platform_windows)) == "Windows" && std::string(lobby_platform_text(lobby_platform_linux)) == "Linux" &&
            std::string(lobby_platform_text(lobby_platform_macos)) == "macOS" && std::string(lobby_platform_text(lobby_platform_unknown)).empty() &&
            std::string(lobby_platform_text(9)).empty(), "builds: the platform words");
    const auto started = [&](Scene& scene) {
        return fine_run(scene, [&] {
            for (auto& program : scene.programs)
                if (program->lobby.status().phase != LobbyPhase::started) return false;
            return true;
        }, 5'000'000);
    };
    const auto everybody = [&](Scene& scene, const std::function<bool(const LobbyStatus&)>& holds) {
        for (auto& program : scene.programs)
            if (!holds(program->lobby.status())) return false;
        return true;
    };
    for (const bool room : {false, true}) {
        const std::string mode = room ? "builds, in a room: " : "builds: ";
        scene_room = room;
        // 1. The same build everywhere: every roster says so, nothing is mixed, and the START leaves the executable strict.
        //    Nor does the lobby look mixed for a moment while a player joins (its build is known from its first JOIN on).
        scene_build = {};
        for (unsigned n = 0; n < 3; ++n) scene_build[n] = {a, lobby_platform_windows};
        {
            Scene scene(3);
            bool looked_mixed = false;
            for (unsigned k = 1; k < 3; ++k) {
                scene.programs[k]->lobby.join(scene.host().node.address());
                fine_run(scene, [&] {
                    looked_mixed = looked_mixed || !everybody(scene, [](const LobbyStatus& s) { return !s.mixed_builds; });
                    return false;
                }, 1'500'000);
            }
            require(!looked_mixed, mode + "a lobby of one build looked mixed for a moment while a player joined");
            require(fine_run(scene, [&] { return everybody(scene, [&](const LobbyStatus& s) {
                        return s.members == 3 && s.member[0].build == a && s.member[1].build == a && s.member[2].build == a && s.member[2].platform == lobby_platform_windows && !s.mixed_builds; }); },
                             3'000'000), mode + "three programs of one build do not all show one build");
            require(scene.host().lobby.start(base(3)) && started(scene), mode + "the start of a lobby of one build");
            require(everybody(scene, [](const LobbyStatus& s) { return !s.mixed_builds; }) && !scene.host().lobby.start_message().any_build &&
                    !scene.programs[1]->lobby.start_message().any_build && !scene.programs[2]->lobby.start_message().any_build,
                    mode + "a lobby of one build started a session that does not compare the executable");
        }
        // 2. Member 1 is another build on another platform: every program's roster names it, the lobby is mixed for all, and
        //    the START carries "any build" to all three. When that member leaves before the start, the lobby is strict again.
        scene_build[1] = {b, lobby_platform_linux};
        std::vector<std::uint8_t> join, start;
        {
            Scene scene(3);
            join_fine(scene);
            require(fine_run(scene, [&] { return everybody(scene, [&](const LobbyStatus& s) {
                        return s.members == 3 && s.member[0].build == a && s.member[0].platform == lobby_platform_windows && s.member[1].build == b &&
                               s.member[1].platform == lobby_platform_linux && s.member[2].build == a && s.mixed_builds; }); },
                             3'000'000), mode + "a member of another build is not shown as such by every program");
            for (const auto& packet : scene.net.log)
                if (packet.bytes.size() > 5 && packet.bytes[5] == 1 && packet.from == scene.programs[1]->node.address()) join = packet.bytes;
            require(scene.host().lobby.start(base(3)) && started(scene), mode + "the start of a mixed lobby");
            require(everybody(scene, [](const LobbyStatus& s) { return s.mixed_builds; }) && scene.host().lobby.start_message().any_build &&
                    scene.programs[1]->lobby.start_message().any_build && scene.programs[2]->lobby.start_message().any_build,
                    mode + "a mixed lobby did not tell every member that the session takes any build");
            for (const auto& packet : scene.net.log)
                if (packet.bytes.size() > 5 && packet.bytes[5] == 4 && packet.to == scene.programs[2]->node.address()) start = packet.bytes;
        }
        {
            Scene scene(3);
            join_fine(scene);
            require(fine_run(scene, [&] { return everybody(scene, [](const LobbyStatus& s) { return s.members == 3 && s.mixed_builds; }); }, 3'000'000), mode + "not mixed");
            scene.programs[1]->lobby.leave();
            require(fine_run(scene, [&] { return scene.host().lobby.status().members == 2 && !scene.host().lobby.status().mixed_builds &&
                                                 scene.programs[2]->lobby.status().members == 2 && !scene.programs[2]->lobby.status().mixed_builds; }, 3'000'000),
                    mode + "the lobby stayed mixed after the member of another build had left");
            require(scene.host().lobby.start(base(2)), mode + "the start after the other build left");
            require(fine_run(scene, [&] { return scene.programs[2]->lobby.status().phase == LobbyPhase::started; }, 5'000'000) &&
                    !scene.host().lobby.start_message().any_build && !scene.programs[2]->lobby.start_message().any_build,
                    mode + "a lobby that is of one build again started a session that does not compare the executable");
        }
        // 3. A member that is another build and SAYS the host's: the lobby cannot know and stays strict. (The session then
        //    refuses it: its identity exchange compares what each program is, not what it said here.)
        scene_build[1] = {a, lobby_platform_windows};
        {
            Scene scene(2);
            join_fine(scene);
            fine_run(scene, never, 1'000'000);
            require(scene.host().lobby.start(base(2)) && started(scene) && !scene.host().lobby.start_message().any_build && !scene.programs[1]->lobby.start_message().any_build,
                    mode + "a member that reports the host's build made the session take any build");
        }
        // 4. The developer's override (SK2_INPUT_ALLOW_BUILD_DIFFERENCE) on ONE program of a lobby of one build, a member or
        //    the host: the START says any build for all (one program with it and one without would refuse each other in the
        //    session); the lobby is not "mixed" for that.
        for (const unsigned who : {2u, 0u}) {
            scene_build[who].any = true;
            Scene scene(3);
            join_fine(scene);
            fine_run(scene, never, 1'000'000);
            require(everybody(scene, [](const LobbyStatus& s) { return !s.mixed_builds; }), mode + "an override made the lobby look mixed");
            require(scene.host().lobby.start(base(3)) && started(scene) && scene.host().lobby.start_message().any_build && scene.programs[1]->lobby.start_message().any_build &&
                    scene.programs[2]->lobby.start_message().any_build && everybody(scene, [](const LobbyStatus& s) { return !s.mixed_builds; }),
                    mode + "the override of program " + std::to_string(who) + " did not reach every member's session");
            scene_build[who].any = false;
        }
        // 5. The wire. A JOIN ends with build (8 bytes), platform and override, a START with the any-build flag: a platform or
        //    a flag beyond the known values is malformed, and changes nothing.
        require(join.size() > 14 + 4 && join[join.size() - 6] == lobby_platform_linux && join[join.size() - 5] == 0 && start.size() > 5 && start[start.size() - 5] == 1,
                mode + "the JOIN or the START on the wire does not end as expected");
        std::uint64_t on_wire = 0;
        for (unsigned i = 0; i < 8; ++i) on_wire |= static_cast<std::uint64_t>(join[join.size() - 14 + i]) << (8 * i);
        require(on_wire == b, mode + "the build in a JOIN is not the member's");
        {
            Scene scene(3);
            join_fine(scene);
            fine_run(scene, never, 1'000'000);
            const auto host_before = scene.host().lobby.status();
            const auto member_before = scene.programs[2]->lobby.status();
            std::vector<std::uint8_t> bad_platform = join, bad_override = join, bad_start = start;
            bad_platform[bad_platform.size() - 6] = 4; // a platform nobody knows
            seal(bad_platform);
            scene.net.send(scene.programs[1]->node.address(), scene.host().node.address(), bad_platform.data(), bad_platform.size());
            bad_override[bad_override.size() - 5] = 2; // neither yes nor no
            seal(bad_override);
            scene.net.send(scene.programs[1]->node.address(), scene.host().node.address(), bad_override.data(), bad_override.size());
            bad_start[bad_start.size() - 5] = 2;
            seal(bad_start);
            scene.net.send(scene.host().node.address(), scene.programs[2]->node.address(), bad_start.data(), bad_start.size());
            fine_run(scene, never, 100'000);
            const auto host_after = scene.host().lobby.status();
            const auto member_after = scene.programs[2]->lobby.status();
            require(host_after.malformed == host_before.malformed + 2 && host_after.member[1].platform == lobby_platform_windows && host_after.member[1].build == a &&
                    host_after.revision == host_before.revision, mode + "a JOIN with an unknown platform or override flag was not dropped as malformed");
            require(member_after.malformed == member_before.malformed + 1 && member_after.phase == LobbyPhase::open, mode + "a START with an any-build flag of 2 was not dropped as malformed");
        }
    }
    std::puts("lobby, builds: one build: strict start; another build among the members: named in every roster, START says any build to all; strict again when it leaves; "
              "a member that reports the host's build keeps the start strict; one program's override reaches all; unknown platform or flag malformed (direct and in a room)");
}
} // namespace

void lobby_group() {
    addresses();
    members_and_links();
    leaving();
    starting();
    hostile_input();
    auto_delay();
    paths();
    room_mode();
    builds();
}
