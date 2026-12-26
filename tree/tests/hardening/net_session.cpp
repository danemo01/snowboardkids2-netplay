// The net feed of the rollback session (SK2_ROLLBACK_FEED=net) on the session fixtures of tests/frame_step.cpp.
//
// The fixtures are compiled into this program as they are (the checkpointable guest, the tape format, the reference child);
// only main() is redirected. A test starts 2, 3 or 4 CHILD PROCESSES of this program at the same time. Each child is one
// endpoint: it runs the fixture guest under the session with the net feed, owns some of the four ports of one authored tape,
// talks to the others over real UDP sockets on 127.0.0.1, and writes what it saw (the last visit of every frontier, the
// session's counters, the transport's counters) to a result file. Between a child's endpoint and its socket sits the
// impairment layer of include/sk2_net_impair.hpp (delay, jitter and so reordering, loss, an outage), so every direction of
// every link can be made bad. Ticks are 5 ms instead of 33 ms and the transport's timers are scaled with them.
//
// What is checked for every session that must work: every child ends `done`; its committed tape equals the authored tape
// for ALL four ports, byte for byte in the record region; the last visit of every frontier equals the straight replay of the
// tape (RDRAM hash, guest outputs, domain digests); every state hash was submitted and compared equal with every peer.
// And for the sessions that must stop: every child stops, with the right reason, and its committed tape is a finalised
// prefix of the authored one. The in-process mutations of the session (TestHooks::mutation 1, 8, 9, 10) are run as
// controls: each must make the check it belongs to fail.
#include "sk2_frame_step.hpp"
#include "sk2_input.hpp"
#include "sk2_tape_domain.hpp"
#include "sk2_rollback.hpp"
#include "sk2_net.hpp"
#include "sk2_net_lobby.hpp"
#include "sk2_net_impair.hpp"
#include "sk2_session_pins.hpp"
#include "sk2_session_notice.hpp"
#include "sk2_net_room.hpp"
#include "sk2_prologue.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/scheduler_observer.hpp"
#include "ultramodern/checkpoint.hpp"
#include "ultramodern/fast_hash.hpp"
#include "json/json.hpp"

#define main sk2_frame_step_fixture_main
#include "../frame_step.cpp"
#undef main

#include <cinttypes>

namespace {
void require(bool condition, const std::string& message) { require(condition, message.c_str()); }

constexpr std::uint64_t ns_period_us = 5000;      // a tick; the product's is 33333
constexpr double ns_timer_scale = 0.15;           // the transport's timers, scaled like the tick
constexpr std::size_t ns_spare_byte = 0x1F000;    // guest RAM inside the checkpoint extent that the fixture guest never touches

// ---- the child -----------------------------------------------------------------------------------------------------------
std::unique_ptr<sk2::net::ImpairedLink> ns_impaired;
sk2::net::Clock* ns_clock = nullptr;
sk2::net::Impairment ns_impairment;
std::uint64_t ns_seed = 1, ns_outage_from_ms = 0, ns_outage_ms = 0, ns_perturb = UINT64_MAX, ns_kill = UINT64_MAX;
double ns_skew = 1.0;
sk2::rollback::Status ns_seen; // the status when the child stopped waiting
bool ns_first_tick = true;
std::int64_t ns_lead_min = 0, ns_lead_max = 0; // in thousandths of a frame
// The same over about 64 ticks: where the clocks ARE, not where one hiccup of a process put them for a moment (the lead is
// measured in time and shows a machine that stood for 12 ms as 2.5 ticks of 5 ms at once).
double ns_lead_slow = 0;
std::int64_t ns_lead_slow_min = 0, ns_lead_slow_max = 0;
const auto ns_epoch = std::chrono::steady_clock::now();
// phase_at=T phase_us=U: at tick T this machine's clock jumps U microseconds ahead, so from then on its ticks start U earlier than
// they would have: a constant offset between the tick clocks of two machines, as a real pair of PCs showed for a whole session.
std::uint64_t ns_phase_at = UINT64_MAX, ns_phase_us = 0;
std::uint64_t ns_mark_at = UINT64_MAX, ns_mark_stretch_us = 0; // mark_at=T: how much this machine had stretched its ticks by tick T
std::atomic<std::uint64_t> ns_phase_ns{0};
std::vector<std::uint64_t> ns_real; // when each tick started, on the clock every child shares

sk2::net::Link* ns_link(sk2::net::Link& udp, sk2::net::Clock& clock) {
    ns_clock = &clock;
    ns_impaired = std::make_unique<sk2::net::ImpairedLink>(udp, clock, ns_impairment, ns_seed);
    return ns_impaired.get();
}
// A machine whose clock runs fast (or slow): real time since the program started, scaled.
std::uint64_t ns_now() {
    const auto real = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ns_epoch).count();
    return 1'000'000'000ull + static_cast<std::uint64_t>(static_cast<double>(real) * ns_skew) + ns_phase_ns.load();
}
void ns_on_tick(std::uint64_t tick, std::uint64_t start_ns) {
    rb_on_tick(tick, start_ns);
    if (tick >= ns_real.size()) ns_real.resize(tick + 1, 0); // a held tick starts again: its last start counts
    ns_real[tick] = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (tick == ns_phase_at) ns_phase_ns.store(ns_phase_us * 1000);
    if (tick == ns_kill) std::_Exit(77); // the program dies: no goodbye, nothing is flushed
    if (ns_first_tick) { // the outage is timed from the first tick, which every endpoint runs at (about) the same instant
        ns_first_tick = false;
        if (ns_outage_ms != 0 && ns_impaired) {
            const std::uint64_t now = ns_clock->now_us();
            ns_impaired->impairment().outage_from = now + ns_outage_from_ms * 1000;
            ns_impaired->impairment().outage_until = now + (ns_outage_from_ms + ns_outage_ms) * 1000;
        }
    }
    const auto net_status = sk2::rollback::status().net;
    if (tick == ns_mark_at) ns_mark_stretch_us = net_status.stretch_total_us;
    const auto lead = static_cast<std::int64_t>(net_status.lead * 1000.0);
    ns_lead_min = std::min(ns_lead_min, lead);
    ns_lead_max = std::max(ns_lead_max, lead);
    ns_lead_slow += (static_cast<double>(lead) - ns_lead_slow) / 64.0;
    ns_lead_slow_min = std::min(ns_lead_slow_min, static_cast<std::int64_t>(ns_lead_slow));
    ns_lead_slow_max = std::max(ns_lead_slow_max, static_cast<std::int64_t>(ns_lead_slow));
}
void ns_on_frontier(std::uint64_t completed) {
    // A machine whose state goes wrong at one frontier (a bad RAM cell, a nondeterministic frame): from there on its guest
    // RAM differs. Written at every visit of that frontier, so a rollback across it does not heal it.
    if (completed == ns_perturb) memory[ns_spare_byte] = 0x5A;
    rb_on_frontier(completed);
}
std::vector<std::string> ns_split(const std::string& text) {
    std::vector<std::string> parts;
    std::size_t at = 0;
    for (;;) {
        const auto comma = text.find(',', at);
        parts.push_back(text.substr(at, comma == std::string::npos ? std::string::npos : comma - at));
        if (comma == std::string::npos) return parts;
        at = comma + 1;
    }
}

void ns_child() {
    const std::filesystem::path result = rb_arg("out"), tape = rb_arg("tape");
    ck_input_mode = true;
    std::vector<sk2::input::Frame> frames;
    std::string error;
    require(sk2::input::load_tape(tape, rb_identity(), false, 0, frames, error), error);
    sk2::input::Identity identity = rb_identity();
    if (!rb_arg("rom").empty()) identity.rom_hash = rb_arg("rom");   // another ROM on this machine
    if (!rb_arg("save").empty()) identity.initial_save_hash = rb_arg("save");
    if (!rb_arg("build").empty()) identity.build_hash = rb_arg("build");
    if (!rb_arg("aspect").empty()) { // another session pin on this machine
        auto pins = sk2::session_pins::get();
        pins.aspect_width = 16;
        pins.aspect_height = 9;
        sk2::session_pins::set(pins);
    }

    sk2::rollback::Settings settings;
    settings.window = static_cast<unsigned>(rb_num("w", 8));
    settings.period_us = static_cast<std::int64_t>(rb_num("period", ns_period_us));
    settings.predict_from = rb_num("p", 4);
    settings.max_catchup = static_cast<unsigned>(rb_num("catchup", 2));
    settings.tape_out = rb_arg("tape_out");
    settings.prologue = rb_arg("prologue");
    if (!rb_arg("log").empty()) settings.log_path = rb_arg("log");
    auto& net = settings.net;
    net.enabled = true;
    net.self = static_cast<unsigned>(rb_num("self", 0));
    auto udp = ns_split(rb_arg("udp"));
    require(net.self < udp.size(), "the child's endpoint index is not in the list of UDP ports");
    if (rb_num("swap", 0)) { // this player listed the addresses the other way round and so claims the other's endpoint index
        std::reverse(udp.begin(), udp.end());
        net.self = static_cast<unsigned>(udp.size()) - 1 - net.self;
    }
    for (const auto& port : udp) net.peers.push_back("127.0.0.1:" + port);
    net.bind = net.peers[net.self];
    const auto owners = ns_split(rb_arg("owners"));
    require(owners.size() == 4, "owners=o0,o1,o2,o3");
    std::vector<unsigned> own;
    for (unsigned port = 0; port < 4; ++port) {
        net.port_owner[port] = owners[port] == "-" ? -1 : std::stoi(owners[port]);
        if (net.port_owner[port] == static_cast<int>(net.self)) own.push_back(port);
    }
    net.input_delay = static_cast<unsigned>(rb_num("d", 1));
    net.hash_every = static_cast<unsigned>(rb_num("k", 10));
    net.timeout_ms = rb_num("timeout", 4000);
    net.linger_ms = rb_num("linger", 3000);
    net.any_build = rb_num("anybuild", 0) != 0;                     // what a lobby's START says (settings_for_lobby()); "envbuild" is the environment's override
    net.routes = rb_arg("routes");                                  // "1-2": the pairs that talk through endpoint 0
    net.test_block = static_cast<unsigned>(rb_num("block", 0));     // bit mask: no direct path to these endpoints
    net.server = rb_arg("server");                                  // "127.0.0.1:port" of a relay server: the routes are pairs through it
    net.server_token = static_cast<std::uint32_t>(rb_num("token", 0)); // this machine's seat in the server's room,
    if (!net.server.empty()) {                                         // and the room slot of every endpoint
        const auto slots = ns_split(rb_arg("slots"));
        for (std::size_t k = 0; k < slots.size() && k < net.server_slot.size(); ++k) net.server_slot[k] = static_cast<std::uint8_t>(std::stoi(slots[k]));
    }

    ns_impairment.delay_us = rb_num("delay_us", 0);
    ns_impairment.jitter_us = rb_num("jitter_us", 0);
    ns_impairment.loss = static_cast<double>(rb_num("loss_permille", 0)) / 1000.0;
    ns_impairment.duplicate = static_cast<double>(rb_num("dup_permille", 0)) / 1000.0;
    ns_seed = rb_num("seed", 1) * 977 + net.self;
    ns_outage_from_ms = rb_num("outage_from", 0);
    ns_outage_ms = rb_num("outage", 0);
    ns_perturb = rb_num("perturb", UINT64_MAX);
    ns_kill = rb_num("kill", UINT64_MAX);
    ns_skew = static_cast<double>(rb_num("skew_permille", 1000)) / 1000.0;
    ns_phase_at = rb_num("phase_at", UINT64_MAX);
    ns_mark_at = rb_num("mark_at", UINT64_MAX);
    ns_phase_us = rb_num("phase_us", 0);

    sk2::rollback::TestHooks hooks;
    hooks.on_frontier = ns_on_frontier;
    hooks.before_event = rb_before_event; // quit_at=<frame>: an orderly quit in the middle of the session
    hooks.on_tick = ns_on_tick;
    hooks.mutation = static_cast<unsigned>(rb_num("mutation", 0));
    hooks.net_link = ns_link;
    hooks.net_timer_scale = static_cast<double>(rb_num("scale_permille", static_cast<std::uint64_t>(ns_timer_scale * 1000.0))) / 1000.0;
    hooks.now_ns = ns_now;

    std::unique_ptr<sk2::rollback::InputSource> source;
    if (rb_arg("source", "tape") == "live") { // the devices of this machine: one slot per own port
        settings.live = true;
        settings.assign_modal = false;
        rb_device_hooks = {};
        sk2::rollback::set_device_hooks(&rb_device_hooks);
        source = std::make_unique<sk2::rollback::LiveSource>(own, std::make_unique<RbFakeSampler>(), &rb_device_hooks);
    } else {
        source = std::make_unique<sk2::rollback::ScriptedSource>(frames);
    }
    sk2::rollback::install(settings, std::move(source), &hooks);
    CkRun run(5000, false, false);
    try {
        if (rb_num("wait_ms", 0)) std::this_thread::sleep_for(std::chrono::milliseconds(rb_num("wait_ms", 0))); // this machine is started later
        // begin() is the game's way in (the source is installed already): it adds the environment's override to what the
        // settings say about the build, and must not take a lobby's decision away.
        require(sk2::rollback::begin(identity, 0, rb_num("envbuild", 0) != 0, error), error);
        step::wake();
        const auto begun_at = std::chrono::steady_clock::now();
        const auto give_up = std::chrono::milliseconds(rb_num("give_up_ms", 0)); // a session that cannot connect: look at it, then leave
        until_for(120000ms, [&] {
            const auto state = sk2::rollback::status().state;
            return state == "done" || state == "halted" || exited.load() || guest_failed.load() ||
                   (give_up.count() != 0 && std::chrono::steady_clock::now() - begun_at > give_up);
        }, "the net session did not end");
        ns_seen = sk2::rollback::status(); // what the player was shown at that moment
        require(!guest_failed.load(), "a fixture guest failed");
        // The game stays up after its session ended (it shows why); the session keeps polling its stopped transport.
        if (rb_num("stay_ms", 0)) std::this_thread::sleep_for(std::chrono::milliseconds(rb_num("stay_ms", 0)));
        run.finish();
        if (ns_impaired) ns_impaired->flush(); // the goodbye (or the reason of a failure) leaves the fixture's bad link too
    } catch (...) { run.abort(); throw; }
    sk2::input::stop();
    require(sk2::input::result().ok || sk2::rollback::status().committed_records == 0,
            "the committed tape did not finalize: " + sk2::input::result().error);
    run.cleanup();
    const auto status = sk2::rollback::status();
    rb_write_result(result, &status);
    std::ofstream out(result, std::ios::app);
    out << "REAL";
    for (const auto time : ns_real) out << ' ' << time;
    out << '\n';
    const auto stat = [&](const std::string& name, std::uint64_t value) { out << "STAT " << name << ' ' << value << '\n'; };
    const auto& n = status.net;
    stat("net_stretch_mark_us", ns_mark_stretch_us);
    stat("net_hashes_taken", n.hashes_taken); stat("net_hashes_submitted", n.hashes_submitted); stat("net_hashes_skipped", n.hashes_skipped);
    stat("net_hash_submitted", n.hash_submitted ? 1 : 0); stat("net_hash_submitted_frame", n.hash_submitted_frame);
    stat("net_stretched_ticks", n.stretched_ticks); stat("net_stretch_total_us", n.stretch_total_us); stat("net_held_ticks", n.held_ticks);
    stat("net_lead_max_plus", static_cast<std::uint64_t>(ns_lead_max + 1'000'000)); stat("net_lead_min_plus", static_cast<std::uint64_t>(ns_lead_min + 1'000'000));
    stat("net_lead_slow_max_plus", static_cast<std::uint64_t>(ns_lead_slow_max + 1'000'000));
    stat("net_lead_slow_min_plus", static_cast<std::uint64_t>(ns_lead_slow_min + 1'000'000));
    stat("net_malformed", n.malformed); stat("net_foreign", n.foreign);
    {
        const auto notice = sk2::session_notice::make(ns_seen, 5);
        out << "TEXT seen_state " << ns_seen.state << '\n' << "TEXT error_kind " << ns_seen.error_kind << '\n';
        if (notice.show) {
            out << "TEXT notice " << notice.headline << '\n';
            std::string all;
            for (const auto& line : notice.lines) all += line + " | ";
            out << "TEXT notice_lines " << all << '\n';
        }
        for (unsigned k = 0; k < ns_seen.net.peers.size(); ++k)
            if (ns_seen.net.peers[k].exists) stat("net_peer" + std::to_string(k) + "_misaddressed", ns_seen.net.peers[k].misaddressed);
    }
    stat("net_impair_sent", ns_impaired ? ns_impaired->sent : 0); stat("net_impair_lost", ns_impaired ? ns_impaired->lost : 0);
    stat("net_relay", n.relay ? 1 : 0); stat("net_relay_forwarding", n.forwarding ? 1 : 0); stat("net_relay_forwarded", n.relay_forwarded);
    stat("net_relay_wrapped", n.relay_wrapped); stat("net_relay_unwrapped", n.relay_unwrapped); stat("net_relay_refused", n.relay_refused);
    stat("net_relay_stray", n.relay_stray); stat("net_relay_blocked", n.relay_blocked); stat("net_relay_queue_dropped", n.relay_queue_dropped);
    stat("net_server_closed", n.server_closed);
    out << "TEXT routes " << n.routes << '\n';
    stat("net_hash_cost_n", n.cost_hash.n); stat("net_hash_cost_total_ns", n.cost_hash.total_ns);
    for (unsigned k = 0; k < n.peers.size(); ++k) {
        const auto& peer = n.peers[k];
        if (!peer.exists) continue;
        const std::string prefix = "net_peer" + std::to_string(k) + "_";
        stat(prefix + "hash_verified", peer.hash_verified ? 1 : 0); stat(prefix + "hash_verified_frame", peer.hash_verified_frame);
        stat(prefix + "hashes_compared", peer.hashes_compared); stat(prefix + "repair_blocks", peer.repair_blocks);
        stat(prefix + "frames_new", peer.frames_new); stat(prefix + "frames_duplicate", peer.frames_duplicate);
        stat(prefix + "lag_max_plus", static_cast<std::uint64_t>((peer.lag_known ? peer.lag_max : 0) + 1'000'000));
        stat(prefix + "rtt_us", peer.rtt_us); stat(prefix + "gone", peer.gone ? 1 : 0); stat(prefix + "via_host", peer.via_host ? 1 : 0);
    }
    out << "TEXT transport " << n.transport << '\n' << "TEXT feed " << status.feed << '\n';
    require(static_cast<bool>(out), "cannot write the net result");
}

// A tape of `frames` records in the fixtures' pattern, written by the recorder (the format every tool reads).
void ns_tape_child() {
    const std::uint64_t frames = rb_num("frames", 240);
    const std::string pattern = rb_arg("pattern", "multi");
    // script=battle:N or battle+:N: the tape begins with that prologue script (as the authored battle tapes of the game do).
    const auto script = sk2::prologue::script(rb_arg("script"));
    require(rb_arg("script").empty() || !script.empty(), "script=battle:N or battle+:N");
    require(sk2::input::start_record(rb_arg("out"), rb_identity(), 0), "cannot record a fixture tape");
    for (std::uint64_t f = 0; f < frames; ++f) {
        auto frame = f < script.size() ? script[static_cast<std::size_t>(f)] : rb_frame(pattern, f);
        if (rb_num("doctor", UINT64_MAX) == f) frame.pads[3].buttons ^= 0x0040; // the same tape with one input of a port nobody owns changed
        require(sk2::input::exchange(static_cast<std::uint16_t>(f), frame) == sk2::input::Status::ready, "tape record failed");
    }
    sk2::input::stop();
    require(sk2::input::result().ok, "a fixture tape did not finalize");
}

// The session's settings from an environment given as a function (sk2::rollback::settings_from): the rules of start() without
// the process. A lobby builds its Settings in code; this is the other side of that equality.
void ns_settings() {
    using Map = std::map<std::string, std::string>;
    const auto parse = [](const Map& map, sk2::rollback::Settings& settings, bool& lobby) {
        return sk2::rollback::settings_from([&map](const char* name) -> const char* {
            const auto found = map.find(name);
            return found == map.end() ? nullptr : found->second.c_str();
        }, settings, lobby);
    };
    const auto refused = [&](Map map, const std::string& part) {
        sk2::rollback::Settings settings;
        bool lobby = false;
        try { parse(map, settings, lobby); }
        catch (const std::runtime_error& error) { return std::string(error.what()).find(part) != std::string::npos; }
        return false;
    };
    const auto rb_root = [] { return std::filesystem::temp_directory_path() / "sk2-settings-test-does-not-exist"; };
    sk2::rollback::Settings settings;
    bool lobby = true;
    require(!parse({}, settings, lobby) && !lobby, "settings: a session without SK2_ROLLBACK_SESSION");
    require(refused({{"SK2_ROLLBACK_WINDOW", "8"}}, "SK2_ROLLBACK_WINDOW needs SK2_ROLLBACK_SESSION=1"), "settings: a stray variable is not refused");
    const Map net{{"SK2_ROLLBACK_SESSION", "1"}, {"SK2_ROLLBACK_SOURCE", "live"}, {"SK2_ROLLBACK_FEED", "net"},
                  {"SK2_ROLLBACK_NET_BIND", "0.0.0.0:7000"}, {"SK2_ROLLBACK_NET_PEERS", "-,100.64.0.2:51000,100.64.0.3:7000"},
                  {"SK2_ROLLBACK_NET_SELF", "0"}, {"SK2_ROLLBACK_NET_PORTS", "0,1,2,-"}, {"SK2_ROLLBACK_INPUT_DELAY", "2"},
                  {"SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS", "30000"}, {"SK2_ROLLBACK_PERIOD_US", "33333"},
                  {"SK2_ROLLBACK_TAPE_OUT", (rb_root() / "settings-none.tape").string()}, {"SK2_ROLLBACK_LOG", (rb_root() / "settings-none.log").string()}};
    require(parse(net, settings, lobby) && !lobby, "settings: the net environment is not a session");
    sk2::rollback::Settings expected;
    expected.live = true;
    expected.delay = {2, 2, 2, 2}; // install() derives the per-port delays of a net session; the parser leaves the live default
    for (unsigned port = 0; port < 4; ++port) expected.delay[port] = 0;
    expected.window = 8;
    expected.period_us = 33333;
    expected.tape_out = rb_root() / "settings-none.tape";
    expected.log_path = rb_root() / "settings-none.log";
    expected.net.enabled = true;
    expected.net.bind = "0.0.0.0:7000";
    expected.net.peers = {"-", "100.64.0.2:51000", "100.64.0.3:7000"};
    expected.net.self = 0;
    expected.net.port_owner = {0, 1, 2, -1};
    expected.net.input_delay = 2;
    expected.net.connect_timeout_ms = 30000;
    require(settings == expected, "settings: the parsed net environment is not the expected Settings");
    sk2::rollback::Settings other = expected;
    other.net.connect_timeout_ms = 0;
    require(!(other == expected), "settings: equality ignores the connect timeout");
    require(refused([&] { Map map = net; map["SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS"] = "soon"; return map; }(), "SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS must be"),
            "settings: a malformed connect timeout is not refused");
    // Netplay mode: nothing is described yet, and nothing else may be set.
    require(parse({{"SK2_ROLLBACK_SESSION", "1"}, {"SK2_ROLLBACK_SOURCE", "lobby"}}, settings, lobby) && lobby, "settings: the lobby source is not recognised");
    require(refused({{"SK2_ROLLBACK_SESSION", "1"}, {"SK2_ROLLBACK_SOURCE", "lobby"}, {"SK2_ROLLBACK_WINDOW", "8"}}, "has no meaning with SK2_ROLLBACK_SOURCE=lobby"),
            "settings: a variable beside the lobby source is not refused");
    // The process itself asked for no lobby: a session cannot be configured in code.
    require(!sk2::rollback::awaiting_configuration(), "settings: a fixture process awaits a lobby");
    bool accepted = true;
    try { sk2::rollback::configure(expected); }
    catch (const std::runtime_error&) { accepted = false; }
    require(!accepted, "settings: configure() without the lobby source was accepted");
    // A lobby's session. What the Netplay screen builds in code for a START (settings_for_lobby) is what the environment it writes
    // beside the run's files (lobby_environment, session-env.txt) gives through the parser: one session, two ways to say it.
    {
        sk2::net::LobbyStart start;
        start.nonce = 77;
        start.members = 3;
        start.address[0] = {(100u << 24) | (64u << 16) | 1u, 7000}; // a member's copy: the host where it joined it
        start.address[1] = {(100u << 24) | (64u << 16) | 2u, 51000};
        start.address[2] = {(192u << 24) | (168u << 16) | (1u << 8) | 20u, 7000};
        start.port_owner = {0, 1, 2, sk2::net::no_owner};
        start.input_delay = 2;
        start.prologue = "battle:3";
        // The tape variant (tests): the parser wants the file to exist.
        const auto source = std::filesystem::temp_directory_path() /
            ("sk2-settings-lobby-source-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tape");
        { std::ofstream file(source); }
        struct Remove { std::filesystem::path path; ~Remove() { std::error_code ignored; std::filesystem::remove(path, ignored); } } remove{source};
        for (const bool routed : {false, true}) { // and with a pair that talks through the host
            start.routes = sk2::net::Routes{};
            if (routed) start.routes.set(1, 2);
            for (unsigned self = 0; self < 3; ++self) {
                for (const auto& tape : {std::filesystem::path(), source}) {
                    const auto built = sk2::rollback::settings_for_lobby(start, self, static_cast<std::uint16_t>(7000 + self), rb_root(), tape);
                    Map map;
                    for (const auto& [name, value] : sk2::rollback::lobby_environment(start, self, static_cast<std::uint16_t>(7000 + self), rb_root(), tape)) map[name] = value;
                    sk2::rollback::Settings parsed;
                    bool by_lobby = true;
                    require(parse(map, parsed, by_lobby) && !by_lobby, "settings: a lobby's environment is not a session");
                    require(parsed == built, "settings: a lobby's environment and its Settings differ for endpoint " + std::to_string(self) +
                            (tape.empty() ? " (live)" : " (tape)") + (routed ? ", with routes" : ""));
                    require(built.net.enabled && built.net.self == self && built.net.peers.size() == 3 && built.net.peers[self] == "-" && built.net.input_delay == 2 &&
                            built.net.connect_timeout_ms == 30000 && built.prologue == "battle:3" && built.live == tape.empty() &&
                            built.net.bind == "0.0.0.0:" + std::to_string(7000 + self) && built.tape_out == rb_root() / "session.tape",
                            "settings: a lobby's Settings are not what its START says");
                    require(built.net.routes == (routed ? "1-2" : "") && built.net.relay_session == (routed ? 77u : 0u) && built.net.test_block == 0,
                            "settings: a lobby's routes are '" + built.net.routes + "'");
                }
            }
        }
    }
    // The routes and the test block by hand.
    {
        Map map = net;
        map["SK2_ROLLBACK_NET_ROUTES"] = "2-1";
        map["SK2_NET_TEST_BLOCK"] = "2";
        sk2::rollback::Settings parsed;
        bool by_lobby = false;
        require(parse(map, parsed, by_lobby) && parsed.net.routes == "1-2" && parsed.net.test_block == 4 && parsed.net.relay_session == 0, "settings: routes by hand");
        map["SK2_ROLLBACK_NET_ROUTES"] = "-";
        map.erase("SK2_NET_TEST_BLOCK");
        require(parse(map, parsed, by_lobby) && parsed.net.routes.empty(), "settings: no routes");
        for (const char* bad : {"0-1", "1-3", "1-2,", "12", "1-1"}) {
            map["SK2_ROLLBACK_NET_ROUTES"] = bad;
            require(refused(map, "SK2_ROLLBACK_NET_ROUTES must list"), std::string("settings: the routes '") + bad + "' were taken");
        }
        map["SK2_ROLLBACK_NET_ROUTES"] = "1-2";
        for (const char* bad : {"0", "3", "1,", "x"}) { // itself, beyond the session, not a list
            map["SK2_NET_TEST_BLOCK"] = bad;
            require(refused(map, "SK2_NET_TEST_BLOCK must list"), std::string("settings: the test block '") + bad + "' was taken");
        }
    }
}

// The fast hash of the state digest: sensitive to every byte, to the length, to the seed and to the split of a chain.
void ns_fast_hash() {
    using ultramodern::fast_hash;
    std::vector<std::uint8_t> data(4099);
    std::uint64_t seed = 0x1234567;
    for (auto& byte : data) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; byte = static_cast<std::uint8_t>(seed >> 56); }
    for (const std::size_t size : {std::size_t{0}, std::size_t{1}, std::size_t{7}, std::size_t{8}, std::size_t{9}, std::size_t{31}, std::size_t{32},
                                   std::size_t{33}, std::size_t{63}, std::size_t{64}, std::size_t{65}, std::size_t{4096}, std::size_t{4099}}) {
        const std::uint64_t whole = fast_hash(data.data(), size);
        require(whole == fast_hash(data.data(), size), "fast hash: not a function of its input");
        require(size == 0 || whole != fast_hash(data.data(), size - 1), "fast hash: the last byte does not count (size " + std::to_string(size) + ")");
        require(whole != fast_hash(data.data(), size, 1), "fast hash: the seed does not count");
        for (std::size_t at = 0; at < size; ++at) { // every single byte, every bit of it
            const std::uint8_t bit = static_cast<std::uint8_t>(1u << (at % 8));
            data[at] ^= bit;
            const bool differs = fast_hash(data.data(), size) != whole;
            data[at] ^= bit;
            require(differs, "fast hash: a flipped bit at offset " + std::to_string(at) + " of " + std::to_string(size) + " bytes went unnoticed");
        }
        if (size >= 2) { // a trailing zero byte is not the same as a shorter range
            std::vector<std::uint8_t> padded(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(size));
            padded.back() = 0;
            require(fast_hash(padded.data(), size) != fast_hash(padded.data(), size - 1), "fast hash: a trailing zero is not told from a shorter range");
        }
    }
    // Two ranges chained are not the concatenation hashed at once, and the order counts.
    const std::uint64_t ab = fast_hash(data.data() + 100, 50, fast_hash(data.data(), 100));
    const std::uint64_t ba = fast_hash(data.data(), 100, fast_hash(data.data() + 100, 50));
    require(ab != ba && ab != fast_hash(data.data(), 150), "fast hash: a chain does not depend on its order or split");
    // No two of 20000 short inputs collide, and the output bits are balanced.
    std::vector<std::uint64_t> seen;
    std::array<unsigned, 64> ones{};
    for (std::uint32_t value = 0; value < 20000; ++value) {
        const std::uint64_t hash = fast_hash(&value, sizeof value);
        seen.push_back(hash);
        for (unsigned bit = 0; bit < 64; ++bit) ones[bit] += (hash >> bit) & 1u;
    }
    std::sort(seen.begin(), seen.end());
    require(std::adjacent_find(seen.begin(), seen.end()) == seen.end(), "fast hash: two of 20000 counters collide");
    for (unsigned bit = 0; bit < 64; ++bit)
        require(ones[bit] > 9500 && ones[bit] < 10500, "fast hash: output bit " + std::to_string(bit) + " is set in " + std::to_string(ones[bit]) + " of 20000");
    // The cost of what a session hashes once per interval: 16.8 MB (the game's checkpoint extents).
    std::vector<std::uint8_t> ram(16'800'000);
    for (std::size_t at = 0; at < ram.size(); at += 4096) ram[at] = static_cast<std::uint8_t>(at >> 12);
    std::uint64_t best = UINT64_MAX, sink = 0;
    for (unsigned round = 0; round < 5; ++round) {
        const auto start = std::chrono::steady_clock::now();
        sink ^= fast_hash(ram.data(), ram.size(), round);
        best = std::min<std::uint64_t>(best, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count()));
    }
    std::uint64_t fnv = 1469598103934665603ull;
    const auto fnv_start = std::chrono::steady_clock::now();
    for (const auto byte : ram) fnv = (fnv ^ byte) * 1099511628211ull;
    const auto fnv_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - fnv_start).count();
    std::printf("net session: fast hash of 16.8 MB: %.2f ms (best of 5); byte-wise FNV-1a of the same: %.2f ms  [%016" PRIx64 " %016" PRIx64 "]\n",
                static_cast<double>(best) / 1000.0, static_cast<double>(fnv_us) / 1000.0, sink, fnv);
}

// The window rule on the scheduler alone, against a ring that behaves exactly like the real one (W + 1 slots, frame f in
// slot f % (W + 1), a restore invalidates the younger slots). Port 1 is remote; its inputs for frames 10 and later come 30
// ticks late, all at once, and differ from what was predicted. With the rule the frames stop W - 1 past frame 10, the ring
// still holds frontier 10 when the inputs come, and one rollback of depth W repairs everything. Without it (mutation 10)
// one more frame runs, its save overwrites what frontier 10 needs, and the correction is impossible.
void ns_scheduler_child() {
    using namespace sk2::rollback;
    constexpr unsigned window = 4;
    struct Ring final : Host {
        std::uint64_t at = 0;
        std::vector<std::int64_t> slots = std::vector<std::int64_t>(window + 1, -1);
        std::uint64_t head() const override { return at; }
        bool slot_valid(std::uint64_t frame) const override { return slots[frame % slots.size()] == static_cast<std::int64_t>(frame); }
        bool can_restore(std::uint64_t frame, std::string&) override { return slot_valid(frame); }
    } ring;
    History history;
    Params params;
    params.delay = {0, 1, 0, 0};
    params.window = window;
    params.predict_from = 0;
    params.mutation = static_cast<unsigned>(rb_num("mutation", 0));
    require(sk2::input::start_session(rb_arg("tape_out"), rb_identity(), 0, &history), "the scheduler fixture could not start a committed tape");
    LocalScheduler scheduler(params, ring, history);
    constexpr std::uint64_t gap_from = 10, gap_ticks = 30, ticks = 80;
    std::uint64_t remote = 0, worst = 0, rollbacks = 0, deepest = 0;
    for (std::uint64_t tick = 0; tick < ticks && !scheduler.halted(); ++tick) {
        scheduler.add_frame_fields(tick, FrameFields{true, 0x0F, 0x0F, {}});
        for (const unsigned pad : {0u, 2u, 3u}) scheduler.add_local_input(pad, tick, PadInput{});
        const std::uint64_t arrived = tick >= gap_from && tick < gap_from + gap_ticks ? gap_from : tick + 1;
        for (; remote < arrived; ++remote) // the remote player starts holding A at frame 10: "repeat the last input" is wrong from there
            scheduler.add_confirmed(1, remote, PadInput{static_cast<std::uint16_t>(remote >= gap_from ? 0x8000 : 0), 0, 0});
        scheduler.begin_tick(tick);
        Event event;
        while (scheduler.next_event(event)) {
            if (event.kind == Event::Kind::save) {
                ring.slots[event.frame % ring.slots.size()] = static_cast<std::int64_t>(event.frame);
                scheduler.event_result(event, true, "");
            } else if (event.kind == Event::Kind::load) {
                require(ring.slot_valid(event.frame), "the scheduler asked for a slot the ring no longer holds");
                ++rollbacks;
                deepest = std::max(deepest, ring.at - event.frame);
                ring.at = event.frame;
                for (auto& slot : ring.slots) if (slot > static_cast<std::int64_t>(event.frame)) slot = -1;
                scheduler.event_result(event, true, "");
            } else {
                if (event.predicted_mask != 0) worst = std::max(worst, event.frame - remote); // how far past the oldest unconfirmed frame
                history.set_served(event.frame, event.inputs, event.predicted_mask);
                ++ring.at;
            }
        }
    }
    const bool halted = scheduler.halted();
    const std::string reason = scheduler.halt_reason();
    const std::uint64_t committed = scheduler.committed();
    sk2::input::stop();
    require(!halted, "the scheduler halted: " + reason);
    require(worst == window - 1, "predicted frames ran " + std::to_string(worst) + " frames past the oldest unconfirmed one, not W - 1 = " + std::to_string(window - 1));
    require(rollbacks == 1 && deepest == window, std::to_string(rollbacks) + " rollbacks, the deepest " + std::to_string(deepest) + ": expected one of depth W");
    require(ring.at == ticks && committed == ticks && scheduler.counters().stalled_ticks >= gap_ticks - window, "the scheduler did not stall through the gap and catch up after it");
}

// ---- the parent ----------------------------------------------------------------------------------------------------------
struct NsTopology { const char* name; unsigned endpoints; const char* owners; };
constexpr NsTopology ns_two{"2 machines", 2, "0,1,-,-"}, ns_three{"3 machines", 3, "0,1,2,-"}, ns_four{"4 machines", 4, "0,1,2,3"},
                     ns_pairs{"2 machines x 2 players", 2, "0,0,1,1"}, ns_mixed{"3 machines, one with 2 players", 3, "0,1,1,2"};

struct NsPeer {
    int code = -1;
    bool reported = false;
    std::string output;
    RbResult result;
    std::filesystem::path committed;
    std::int64_t lead_max() const { return static_cast<std::int64_t>(result.at("net_lead_max_plus")) - 1'000'000; }
    std::int64_t lead_min() const { return static_cast<std::int64_t>(result.at("net_lead_min_plus")) - 1'000'000; }
    std::int64_t lead_slow_max() const { return static_cast<std::int64_t>(result.at("net_lead_slow_max_plus")) - 1'000'000; }
    std::int64_t lead_slow_min() const { return static_cast<std::int64_t>(result.at("net_lead_slow_min_plus")) - 1'000'000; }
    std::string state() const { const auto found = result.text.find("state"); return found == result.text.end() ? "" : found->second; }
    std::string error() const { return text("error"); }
    std::string text(const std::string& key) const { const auto found = result.text.find(key); return found == result.text.end() ? "" : found->second; }
};

struct NsEnv {
    std::filesystem::path root;
    std::map<std::string, std::filesystem::path> tapes;
    std::map<std::string, RbResult> references;
    int serial = 0;
    NsEnv() {
        root = std::filesystem::temp_directory_path() /
            ("sk2-net-session-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directory(root);
    }
    ~NsEnv() { std::error_code ignored; std::filesystem::remove_all(root, ignored); }
    const std::filesystem::path& tape(std::uint64_t frames, const std::string& extra = "") {
        auto& path = tapes[std::to_string(frames) + "|" + extra];
        if (path.empty()) {
            path = root / ("tape-" + std::to_string(tapes.size()) + ".tape");
            const auto made = rb_exec("--net-tape out=" + path.string() + " frames=" + std::to_string(frames) + " " + extra, root / "tape.log");
            require(made.code == 0, "the fixture tape was not written:\n" + made.output);
        }
        return path;
    }
    // The straight replay of the tape: the last (only) visit of every frontier.
    const RbResult& reference(std::uint64_t frames) {
        auto found = references.find(std::to_string(frames));
        if (found == references.end()) {
            const auto out = root / ("reference-" + std::to_string(frames) + ".txt");
            const auto ran = rb_exec("--rollback-child scenario=ref out=" + out.string() + " tape=" + tape(frames).string() + " frames=" + std::to_string(frames),
                                     root / "reference.log");
            require(ran.code == 0, "the reference replay failed:\n" + ran.output);
            found = references.emplace(std::to_string(frames), rb_parse(out)).first;
        }
        return found->second;
    }
    // Free UDP ports on 127.0.0.1, one per endpoint: bound once here to find them, then released for the children.
    static std::string udp_ports(unsigned count) {
        std::vector<std::unique_ptr<sk2::net::UdpLink>> links;
        std::string text;
        for (unsigned index = 0; index < count; ++index) {
            links.push_back(std::make_unique<sk2::net::UdpLink>());
            std::string error;
            require(links.back()->open("127.0.0.1:0", error), "no free UDP port: " + error);
            text += (index ? "," : "") + std::to_string(links.back()->local_port());
        }
        return text;
    }
    // One session: every endpoint is a child process, all started together. `each[i]` are endpoint i's own options;
    // `tapes_of[i]` its tape when it is not the common one.
    std::vector<NsPeer> run(const NsTopology& topology, std::uint64_t frames, const std::string& common, const std::vector<std::string>& each = {},
                            const std::vector<std::filesystem::path>& tapes_of = {}) {
        const auto id = std::to_string(++serial);
        const std::string udp = udp_ports(topology.endpoints);
        std::vector<NsPeer> peers(topology.endpoints);
        std::vector<std::thread> threads;
        for (unsigned index = 0; index < topology.endpoints; ++index) {
            const auto tag = id + "-" + std::to_string(index);
            const auto out = root / ("result-" + tag + ".txt");
            peers[index].committed = root / ("committed-" + tag + ".tape");
            const auto source = index < tapes_of.size() && !tapes_of[index].empty() ? tapes_of[index] : tape(frames);
            const std::string arguments = "--net-child out=" + out.string() + " tape=" + source.string() + " tape_out=" + peers[index].committed.string() +
                " self=" + std::to_string(index) + " udp=" + udp + " owners=" + topology.owners + " " + common + " " +
                (index < each.size() ? each[index] : std::string());
            threads.emplace_back([this, &peers, index, arguments, tag, out] {
                const auto ran = rb_exec(arguments, root / ("log-" + tag + ".txt"));
                peers[index].code = ran.code;
                peers[index].output = ran.output;
                if (std::filesystem::exists(out)) {
                    peers[index].result = rb_parse(out);
                    peers[index].reported = true;
                }
            });
        }
        for (auto& thread : threads) thread.join();
        return peers;
    }
};

std::string ns_describe(const std::vector<NsPeer>& peers) {
    std::string text;
    for (std::size_t index = 0; index < peers.size(); ++index) {
        text += "\n  endpoint " + std::to_string(index) + ": exit " + std::to_string(peers[index].code);
        if (peers[index].reported) text += ", state " + peers[index].state() + ", error '" + peers[index].error() + "'";
        else text += ", no result; output: " + peers[index].output;
    }
    return text;
}

struct NsTotals { std::uint64_t rollbacks = 0, resim = 0, stalled = 0, held = 0, repairs = 0, max_depth = 0, lost = 0, sent = 0; std::int64_t lag = -1000; };

// A session that must have worked: see the head of this file.
NsTotals ns_expect_clean(NsEnv& env, const std::string& label, const std::vector<NsPeer>& peers, std::uint64_t frames, unsigned every,
                         std::uint64_t prologue = 0) {
    const auto& reference = env.reference(frames);
    // The transport counts from the end of the prologue: the hashed frontiers are prologue, prologue + every, ...
    const std::uint64_t hashes = (frames - prologue) / every + 1, last_hash = prologue + (hashes - 1) * every;
    NsTotals totals;
    for (std::size_t index = 0; index < peers.size(); ++index) {
        const auto& peer = peers[index];
        const std::string who = label + ", endpoint " + std::to_string(index);
        require(peer.code == 0 && peer.reported && peer.state() == "done" && peer.error().empty(), label + ": the session did not end well:" + ns_describe(peers));
        const auto& r = peer.result;
        require(r.at("head") == frames && r.at("committed_records") == frames && r.at("committed_ok") == 1 && r.at("uncorrectable") == 0,
                who + ": simulated " + std::to_string(r.at("head")) + " and committed " + std::to_string(r.at("committed_records")) + " of " + std::to_string(frames) + " frames");
        rb_check_committed(env.tape(frames), peer.committed, frames); // every port, byte for byte
        const auto difference = rb_first_difference(reference, r, frames);
        require(difference == -1, who + ": frontier " + std::to_string(difference) + " differs from the straight replay of the tape");
        require(r.at("net_hashes_submitted") == hashes && r.at("net_hashes_skipped") == 0 && r.at("net_hash_submitted_frame") == last_hash,
                who + ": submitted " + std::to_string(r.at("net_hashes_submitted")) + " state hashes, the last for frame " + std::to_string(r.at("net_hash_submitted_frame")));
        for (std::size_t k = 0; k < peers.size(); ++k) {
            if (k == index) continue;
            const std::string prefix = "net_peer" + std::to_string(k) + "_";
            require(r.at(prefix + "hash_verified") == 1 && r.at(prefix + "hash_verified_frame") == last_hash && r.at(prefix + "hashes_compared") == hashes,
                    who + ": compared " + std::to_string(r.at(prefix + "hashes_compared")) + " hashes with endpoint " + std::to_string(k) + ", through frame " +
                    std::to_string(r.at(prefix + "hash_verified_frame")) + " of " + std::to_string(last_hash));
            totals.repairs += r.at(prefix + "repair_blocks");
            totals.lag = std::max(totals.lag, static_cast<std::int64_t>(r.at(prefix + "lag_max_plus")) - 1'000'000);
        }
        require(r.at("net_malformed") == 0, who + ": the transport rejected datagrams of its own peers");
        require(r.at("unsafe_steps") == 0 && r.at("ring_gaps") == 0 && r.at("restore_refusals") == 0, who + ": the ring was not sound");
        totals.rollbacks += r.at("rollbacks");
        totals.resim += r.at("resim_frames");
        totals.stalled += r.at("stalled_ticks");
        totals.held += r.at("net_held_ticks");
        totals.lost += r.at("net_impair_lost");
        totals.sent += r.at("net_impair_sent");
        for (std::uint64_t depth = 1; depth <= 12; ++depth) {
            const auto found = r.stat.find("depth_" + std::to_string(depth));
            if (found != r.stat.end() && found->second != 0) totals.max_depth = std::max(totals.max_depth, depth);
        }
    }
    std::printf("net session: %-44s rollbacks %4" PRIu64 ", deepest %2" PRIu64 ", resimulated %5" PRIu64 ", stalled %4" PRIu64 ", held %4" PRIu64
                ", latest input %3" PRId64 " ticks late, repairs %3" PRIu64 ", datagrams lost %" PRIu64 " of %" PRIu64 "\n",
                label.c_str(), totals.rollbacks, totals.max_depth, totals.resim, totals.stalled, totals.held, totals.lag, totals.repairs, totals.lost, totals.sent);
    std::fflush(stdout);
    return totals;
}

// A session that must have stopped: every endpoint that reports is halted, and what it committed is a finalised prefix of
// the tape, equal on all of them as far as each got (rb_check_committed compares bytes with the source).
void ns_expect_prefixes(NsEnv& env, const std::string& label, const std::vector<NsPeer>& peers, std::uint64_t frames) {
    for (std::size_t index = 0; index < peers.size(); ++index) {
        const auto& peer = peers[index];
        if (!peer.reported) continue;
        const auto committed = peer.result.at("committed_records");
        require(committed <= frames, label + ": more records committed than the tape holds");
        if (committed != 0) rb_check_committed(env.tape(frames), peer.committed, committed);
    }
}

void ns_case() {
    NsEnv env;
    const std::string bad = "delay_us=3750 jitter_us=4500";             // 40 +- 15 ms at 33 ms ticks: 0.75 to 1.65 ticks one way
    const std::uint64_t frames = 240;
    const unsigned every = 10;

    // 1. A clean link: every topology.
    for (const auto& topology : {ns_two, ns_three, ns_four, ns_pairs, ns_mixed})
        ns_expect_clean(env, std::string(topology.name) + ", clean link", env.run(topology, frames, ""), frames, every);

    // 2. Delay and jitter: remote inputs arrive after their frame was simulated, on every endpoint of every topology.
    for (const auto& topology : {ns_two, ns_three, ns_four, ns_pairs, ns_mixed}) {
        const auto peers = env.run(topology, frames, bad + " seed=" + std::to_string(topology.endpoints));
        const auto totals = ns_expect_clean(env, std::string(topology.name) + ", 40+-15 ms", peers, frames, every);
        for (std::size_t index = 0; index < peers.size(); ++index)
            require(peers[index].result.at("rollbacks") > 0, std::string(topology.name) + ": endpoint " + std::to_string(index) + " never rolled back on a late link");
        require(totals.lag >= 1, "a delayed link delivered every input in time");
    }

    // 3. Loss: 2% and 20% on top of the delay; then jitter far larger than a tick (datagrams overtake each other).
    ns_expect_clean(env, "2 machines, 40+-15 ms, 2% loss", env.run(ns_two, frames, bad + " loss_permille=20 seed=11"), frames, every);
    ns_expect_clean(env, "4 machines, 40+-15 ms, 2% loss", env.run(ns_four, frames, bad + " loss_permille=20 seed=12"), frames, every);
    {
        const auto totals = ns_expect_clean(env, "2 machines, 40+-15 ms, 20% loss", env.run(ns_two, frames, bad + " loss_permille=200 seed=13"), frames, every);
        require(totals.lost > 0 && totals.rollbacks > 0, "20% loss lost nothing");
        ns_expect_clean(env, "3 machines, 40+-15 ms, 20% loss", env.run(ns_three, frames, bad + " loss_permille=200 seed=14"), frames, every);
    }
    ns_expect_clean(env, "2 machines, 10+-100 ms (reordering), 5% dup", env.run(ns_two, frames, "delay_us=1500 jitter_us=15000 dup_permille=50 seed=15"), frames, every);
    ns_expect_clean(env, "3 machines, one x2, reordering, 10% loss", env.run(ns_mixed, frames, "delay_us=1500 jitter_us=15000 loss_permille=100 seed=16"), frames, every);

    // 4. An outage far longer than the redundancy (8 frames) and the window (8 frames), shorter than the timeout: every
    //    machine stops at the window, holds its tick clock, and goes on when the link is back; the missing frames come as
    //    repairs.
    {
        const std::uint64_t longer = 400;
        const std::string outage = bad + " outage_from=500 outage=600 timeout=4000 k=10";
        for (const auto& topology : {ns_two, ns_three}) {
            const auto peers = env.run(topology, longer, outage + " seed=2" + std::to_string(topology.endpoints));
            const auto totals = ns_expect_clean(env, std::string(topology.name) + ", 600 ms outage (120 ticks)", peers, longer, every);
            require(totals.stalled > 0 && totals.held > 0, "an outage of 120 ticks stalled nobody");
            require(totals.repairs > 0, "an outage longer than the redundancy was healed without a repair");
            for (const auto& peer : peers) // the window bounded every rollback: none had to reach behind the ring
                require(peer.result.at("deep_rollbacks") == 0 && peer.result.at("restores") == peer.result.at("rollbacks"), "a rollback could not use the slot of its frame");
        }
        // Control: the window rule on the scheduler alone (deterministic, no network), with the rule and without it (mutation 10).
        const auto ruled = rb_exec("--net-scheduler tape_out=" + (env.root / "scheduler-1.tape").string(), env.root / "scheduler-1.log");
        require(ruled.code == 0, "the window rule failed on the scheduler alone:\n" + ruled.output);
        const auto unruly = rb_exec("--net-scheduler mutation=10 tape_out=" + (env.root / "scheduler-2.tape").string(), env.root / "scheduler-2.log");
        require(unruly.code != 0 && unruly.output.find("no restorable slot within window 4 for frame 10") != std::string::npos,
                "without the window rule a late input could still be corrected: the rule's fixture proves nothing:\n" + unruly.output);
    }

    // 5. The local input delay: with 3 frames of it the same late link needs (almost) no prediction; with none it needs more.
    {
        const auto none = ns_expect_clean(env, "2 machines, 40+-15 ms, input delay 0", env.run(ns_two, frames, bad + " d=0 seed=31"), frames, every);
        const auto three = ns_expect_clean(env, "2 machines, 40+-15 ms, input delay 3", env.run(ns_two, frames, bad + " d=3 seed=31"), frames, every);
        require(three.resim * 4 < none.resim + 4, "an input delay of 3 frames did not spare re-simulation: " + std::to_string(three.resim) + " frames against " +
                std::to_string(none.resim));
        ns_expect_clean(env, "2 machines x 2 players, 2% loss, input delay 8", env.run(ns_pairs, frames, bad + " d=8 loss_permille=20 seed=32"), frames, every);
        ns_expect_clean(env, "3 machines, window 3, hash every frame", env.run(ns_three, frames, bad + " w=3 k=1 seed=33"), frames, 1);
    }

    // 5b. Relay through the host (include/sk2_net_relay.hpp). Machines that have no path to each other: each drops what it
    //     would send to the other directly and what would come from it (block=<bit mask>), and the session's routes say that
    //     endpoint 0 carries the pair. Three machines with 1<->2 through the host and four as a pure star (only the host is
    //     reachable), on a clean link and on the late, lossy one. The host forwards from its own thread.
    {
        const std::vector<std::string> pair_block = {"", "block=4", "block=2"};              // 1 has no path to 2, 2 none to 1
        const std::vector<std::string> star_block = {"", "block=12", "block=10", "block=6"}; // the members reach only endpoint 0
        const auto check = [&](const std::string& label, const std::vector<NsPeer>& peers, const std::string& routes) {
            std::int64_t direct = -1000, relayed = -1000;
            std::uint64_t wrapped = 0, unwrapped = 0;
            for (std::size_t index = 0; index < peers.size(); ++index) {
                const auto& r = peers[index].result;
                const std::string who = label + ", endpoint " + std::to_string(index);
                require(peers[index].text("routes") == routes && r.at("net_relay") == 1, who + ": the session's routes are '" + peers[index].text("routes") + "'");
                require(r.at("net_relay_refused") == 0 && r.at("net_relay_stray") == 0 && r.at("net_relay_queue_dropped") == 0 && r.at("net_relay_blocked") == 0,
                        who + ": the relay link dropped datagrams (refused " + std::to_string(r.at("net_relay_refused")) + ", blocked " + std::to_string(r.at("net_relay_blocked")) +
                        ": something was sent on a path that does not exist)");
                require((r.at("net_relay_forwarding") == 1) == (index == 0) && (r.at("net_relay_forwarded") != 0) == (index == 0), who + ": forwarding is not the host's alone");
                wrapped += r.at("net_relay_wrapped");
                unwrapped += r.at("net_relay_unwrapped");
                for (std::size_t k = 0; k < peers.size(); ++k) {
                    if (k == index) continue;
                    const std::string prefix = "net_peer" + std::to_string(k) + "_";
                    auto& worst = r.at(prefix + "via_host") == 1 ? relayed : direct;
                    worst = std::max(worst, static_cast<std::int64_t>(r.at(prefix + "lag_max_plus")) - 1'000'000);
                    if (r.at(prefix + "via_host") == 1) require(r.at(prefix + "rtt_us") != 0, who + ": no round trip over the relayed pair with endpoint " + std::to_string(k));
                }
            }
            const auto forwarded = peers[0].result.at("net_relay_forwarded");
            require(relayed > -1000 && wrapped > 0 && unwrapped > 0 && forwarded > 0, label + ": nothing was relayed");
            std::printf("net session:   relay: host forwarded %" PRIu64 " datagrams; latest input over a direct pair %" PRId64 " ticks late, over a relayed pair %" PRId64 "\n",
                        forwarded, direct, relayed);
            return relayed;
        };
        for (const bool late : {false, true}) {
            const std::string link = late ? bad + " loss_permille=20" : std::string();
            const std::string name = late ? "40+-15 ms, 2% loss" : "clean link";
            const auto three = env.run(ns_three, frames, link + " routes=1-2 seed=51", pair_block);
            ns_expect_clean(env, "3 machines, 1<->2 through the host, " + name, three, frames, every);
            const auto lag_three = check("3 machines, 1<->2 through the host, " + name, three, "1-2");
            const auto four = env.run(ns_four, frames, link + " routes=1-2,1-3,2-3 seed=52", star_block);
            ns_expect_clean(env, "4 machines, a pure star, " + name, four, frames, every);
            const auto lag_four = check("4 machines, a pure star, " + name, four, "1-2,1-3,2-3");
            if (!late) require(lag_three <= 2 && lag_four <= 2, "a relayed pair on a clean loopback link was " + std::to_string(std::max(lag_three, lag_four)) + " ticks late");
        }
        // A pair that the routes do not name is not relayed just because the machines could not talk: without the route the
        // two blocked machines never link, and nobody starts (the session waits; here it is left after a moment).
        const auto apart = env.run(ns_three, frames, "give_up_ms=1500", pair_block);
        for (std::size_t index = 0; index < apart.size(); ++index)
            require(apart[index].reported && apart[index].state() != "done" && apart[index].result.at("committed_records") == 0 &&
                        (index == 0 || apart[index].result.at("net_relay_blocked") > 0),
                    "machines without a path to each other ran a session without a route: the block proves nothing:" + ns_describe(apart));
        // The routes are part of what must be equal: one machine with other routes is told so, by name.
        const auto odd = env.run(ns_three, frames, "give_up_ms=3000", {"routes=1-2", "routes=1-2", ""});
        bool named = false;
        for (const auto& peer : odd) named = named || (peer.reported && peer.error().find("routes differ") != std::string::npos);
        require(named, "a machine with other routes was not told that the routes differ:" + ns_describe(odd));
    }

    // 5c. Relay through a SERVER (include/sk2_net_room.hpp): the sessions' relayed pairs go through a real RoomServer on a
    //     loopback socket, served by a thread that sleeps on the socket as the program sk2-relay-server does. The seats in a
    //     room are taken here (a RoomLink per endpoint enters the room) and given to the machines as a lobby would; a
    //     machine's first datagram then comes from another port than its seat was taken from, which the server follows by
    //     the seat's token ("moved"). Two machines whose only pair goes through the server, three with every pair through
    //     it (also on the late, lossy link), three with only the host's pair with machine 1 through it.
    {
        struct RealClock final : sk2::net::Clock {
            std::uint64_t now_us() noexcept override {
                return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
            }
        };
        sk2::net::UdpLink socket;
        std::string why;
        require(socket.open("127.0.0.1:0", why), "relay server: " + why);
        RealClock server_clock;
        sk2::net::RoomServerConfig server_config;
        server_config.secret = {0x51u, 0x4Bu, 0x32u, 0x53u};
        sk2::net::RoomServer server(server_config, socket, server_clock);
        std::mutex server_lock; // the server is used by its thread and, for its counters, by this one
        std::atomic<bool> server_stop{false};
        std::thread server_thread([&] {
            while (!server_stop.load(std::memory_order_acquire)) {
                socket.wait_readable(5);
                std::lock_guard<std::mutex> guard(server_lock);
                server.poll();
            }
        });
        struct Stopper { // also when a check throws: a running thread must not outlive its server
            std::atomic<bool>& stop;
            std::thread& thread;
            ~Stopper() {
                stop.store(true, std::memory_order_release);
                if (thread.joinable()) thread.join();
            }
        } stopper{server_stop, server_thread};
        const auto counters = [&] {
            std::lock_guard<std::mutex> guard(server_lock);
            return server.counters();
        };
        const std::string server_address = "127.0.0.1:" + std::to_string(socket.local_port());
        sk2::net::Address server_at;
        require(sk2::net::parse_address_text(server_address, 0, server_at), "relay server: its own address");
        // A room for `count` endpoints: the tokens of slots 0..count-1. The links that took the seats are given up without a
        // LEAVE, as a game gives up its lobby when the session starts.
        const auto seats = [&](unsigned count) {
            std::vector<std::uint32_t> tokens;
            std::vector<std::unique_ptr<sk2::net::UdpLink>> links;
            std::vector<std::unique_ptr<sk2::net::RoomLink>> rooms;
            RealClock clock;
            std::string code;
            for (unsigned k = 0; k < count; ++k) {
                links.push_back(std::make_unique<sk2::net::UdpLink>());
                require(links.back()->open("127.0.0.1:0", why), "relay server: a seat's socket: " + why);
                sk2::net::RoomLinkConfig config;
                config.server = server_at;
                config.nonce = 4000 + k;
                rooms.push_back(std::make_unique<sk2::net::RoomLink>(config, *links.back(), clock));
                if (k == 0) rooms.back()->create();
                else rooms.back()->join(code);
                bool inside = false;
                for (unsigned waited = 0; waited < 3000 && !inside; ++waited) {
                    for (auto& room : rooms) room->poll();
                    inside = rooms.back()->status().phase == sk2::net::RoomPhase::inside;
                    if (!inside) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                require(inside && rooms.back()->status().slot == k, "relay server: seat " + std::to_string(k) + " was not given");
                if (k == 0) code = rooms.back()->status().code;
                tokens.push_back(rooms.back()->token());
            }
            rooms[0]->lock();
            for (unsigned waited = 0; waited < 20; ++waited) {
                for (auto& room : rooms) room->poll();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return tokens;
        };
        const auto through = [&](const std::string& label, const NsTopology& topology, const std::string& routes, const std::vector<unsigned>& blocks,
                                 unsigned relayed_machines, const std::string& link) {
            const std::vector<std::uint32_t> tokens = seats(topology.endpoints);
            const sk2::net::RoomServerCounters before = counters();
            std::string slots;
            std::vector<std::string> each;
            for (unsigned k = 0; k < topology.endpoints; ++k) {
                slots += (k ? "," : "") + std::to_string(k);
                each.push_back("token=" + std::to_string(tokens[k]) + " block=" + std::to_string(blocks[k]));
            }
            const auto peers = env.run(topology, frames, link + " routes=" + routes + " server=" + server_address + " slots=" + slots + " seed=61", each);
            ns_expect_clean(env, label, peers, frames, every);
            std::uint64_t wrapped = 0, unwrapped = 0;
            for (unsigned index = 0; index < peers.size(); ++index) {
                const auto& r = peers[index].result;
                const std::string who = label + ", machine " + std::to_string(index);
                require(peers[index].text("routes") == routes && r.at("net_relay") == 1 && r.at("net_relay_forwarding") == 0, who + ": the session's routes are '" + peers[index].text("routes") + "'");
                require(r.at("net_relay_refused") == 0 && r.at("net_relay_stray") == 0 && r.at("net_server_closed") == 0,
                        who + ": its link to the server dropped datagrams (refused " + std::to_string(r.at("net_relay_refused")) + ", stray " + std::to_string(r.at("net_relay_stray")) + ")");
                wrapped += r.at("net_relay_wrapped");
                unwrapped += r.at("net_relay_unwrapped");
            }
            const sk2::net::RoomServerCounters after = counters();
            require(wrapped > 0 && unwrapped > 0 && after.forwarded > before.forwarded && after.forwarded - before.forwarded <= wrapped, label + ": nothing went through the server");
            require(after.refused == before.refused, label + ": the server refused " + std::to_string(after.refused - before.refused) + " datagrams of a clean session");
            require(after.members_moved - before.members_moved == relayed_machines, label + ": the server followed " + std::to_string(after.members_moved - before.members_moved) +
                                                                                        " machines to their session ports, not " + std::to_string(relayed_machines));
            std::printf("net session:   server: forwarded %" PRIu64 " of %" PRIu64 " wrapped datagrams, followed %" PRIu64 " machines to their ports, refused 0\n",
                        after.forwarded - before.forwarded, wrapped, after.members_moved - before.members_moved);
        };
        through("2 machines through a relay server", ns_two, "0-1", {2, 1}, 2, "");
        through("3 machines, every pair through a relay server", ns_three, "0-1,0-2,1-2", {6, 5, 3}, 3, "");
        through("3 machines, every pair through a relay server, 40+-15 ms, 2% loss", ns_three, "0-1,0-2,1-2", {6, 5, 3}, 3, bad + " loss_permille=20");
        through("3 machines, only 0<->1 through a relay server", ns_three, "0-1", {2, 1, 0}, 2, "");
    }

    // 6. A machine whose clock runs 2% fast, for 1500 ticks: without time sync it would end 30 frames ahead. With it the
    //    fast machine stretches its ticks and stays within about a frame; the slow one is never the one that waits.
    {
        const std::uint64_t many = 1500;
        const std::string options = "delay_us=3000 jitter_us=1500 k=30 seed=41";
        const auto peers = env.run(ns_two, many, options, {"skew_permille=1020", ""});
        ns_expect_clean(env, "2 machines, one clock 2% fast, 1500 ticks", peers, many, 30);
        const auto& fast = peers[0];
        const auto& slow = peers[1];
        std::printf("net session:   fast machine: lead %.2f .. %.2f frames, %" PRIu64 " ticks stretched by %.1f ms in total, %" PRIu64 " held; "
                    "slow machine: lead %.2f .. %.2f, %" PRIu64 " stretched, %" PRIu64 " held\n", static_cast<double>(fast.lead_min()) / 1000.0,
                    static_cast<double>(fast.lead_max()) / 1000.0, fast.result.at("net_stretched_ticks"), static_cast<double>(fast.result.at("net_stretch_total_us")) / 1000.0,
                    fast.result.at("net_held_ticks"), static_cast<double>(slow.lead_min()) / 1000.0, static_cast<double>(slow.lead_max()) / 1000.0,
                    slow.result.at("net_stretched_ticks"), slow.result.at("net_held_ticks"));
        std::printf("net session:   averaged over 64 ticks: fast machine %.2f .. %.2f frames, slow machine %.2f .. %.2f; the slow machine stretched by %.1f ms in total\n",
                    static_cast<double>(fast.lead_slow_min()) / 1000.0, static_cast<double>(fast.lead_slow_max()) / 1000.0,
                    static_cast<double>(slow.lead_slow_min()) / 1000.0, static_cast<double>(slow.lead_slow_max()) / 1000.0,
                    static_cast<double>(slow.result.at("net_stretch_total_us")) / 1000.0);
        require(fast.lead_slow_max() < 2500 && slow.lead_slow_min() > -2500, "time sync let the clocks drift apart by more than 2.5 frames");
        // 2% of 1500 ticks is 30 periods (150 ms): the fast machine gave back about that much.
        require(fast.result.at("net_stretch_total_us") > 90'000 && fast.result.at("net_stretch_total_us") < 260'000,
                "the fast machine stretched its ticks by " + std::to_string(fast.result.at("net_stretch_total_us")) + " us in total, not by about 150 ms");
        // The correction falls on the machine that is ahead. Judged by the TIME given back, not by the number of ticks: on a loaded
        // test machine every hiccup of one process puts the other ahead for a moment, which it answers with many small stretches.
        require(fast.result.at("net_stretch_total_us") > 2 * slow.result.at("net_stretch_total_us"),
                "the machine that was behind gave back " + std::to_string(slow.result.at("net_stretch_total_us")) + " us, the fast one " +
                    std::to_string(fast.result.at("net_stretch_total_us")) + ": the correction did not fall on the fast machine");
        require(fast.result.at("net_held_ticks") + slow.result.at("net_held_ticks") < 30, "the clocks were kept together by stalling, not by time sync");
        // Control (mutation 8: never stretch): the same pair drifts until the window stops the fast machine.
        const auto drift = env.run(ns_two, many, options + " mutation=8", {"skew_permille=1020", ""});
        require(drift[0].reported && (drift[0].lead_slow_max() >= 2500 || drift[0].result.at("net_held_ticks") >= 30),
                "without time sync a clock that is 2% fast stayed within the bound: the bound proves nothing");
        std::printf("net session:   control without time sync: lead up to %.2f frames, %" PRIu64 " ticks held at the window\n",
                    static_cast<double>(drift[0].lead_max()) / 1000.0, drift[0].result.at("net_held_ticks"));
        // A 1% slow machine among three.
        ns_expect_clean(env, "3 machines, one clock 1% slow, 600 ticks", env.run(ns_three, 600, options, {"", "skew_permille=990", ""}), 600, 30);
    }

    // 6b. A constant offset of less than a frame, at the product's period and timers (33.3 ms ticks, a report four times a second,
    //     60 ms round trip). At tick 150 the clock of machine 0 jumps 10 ms ahead: its ticks now start 0.3 period before the other
    //     machine's, so it sees the other's inputs 10 ms later than the other sees its own. A count of frames cannot see that and
    //     the old dead band (0.75 frame) left it alone for a whole real session. Now the machine that is ahead gives the 10 ms back
    //     within a few seconds, and then nothing moves: the machine that was behind does not stretch, and the total stretch is what
    //     the offset was. Control (mutation 8, no time sync): the offset stays.
    {
        const std::uint64_t many = 480, step_at = 120, settled = 300;
        const std::string options = "period=33333 scale_permille=1000 delay_us=30000 jitter_us=3000 k=30 seed=43 timeout=10000 linger=3000 mark_at=" +
                                    std::to_string(step_at);
        const auto offset = [&](const std::vector<NsPeer>& peers, std::uint64_t from, std::uint64_t to) { // mean of (machine 0 - machine 1), in periods
            const auto& a = peers[0].result.real;
            const auto& b = peers[1].result.real;
            require(a.size() >= to && b.size() >= to, "a machine did not report when its ticks started");
            double sum = 0;
            for (std::uint64_t t = from; t < to; ++t) sum += (static_cast<double>(a[t]) - static_cast<double>(b[t])) / 33'333'000.0;
            return sum / static_cast<double>(to - from);
        };
        const std::vector<std::string> stepped = {"phase_at=" + std::to_string(step_at) + " phase_us=10000", ""};
        const auto synced = env.run(ns_two, many, options, stepped);
        ns_expect_clean(env, "2 machines, one tick clock 0.3 frame ahead from tick 120, product timing", synced, many, 30);
        const auto control = env.run(ns_two, many, options + " mutation=8", stepped);
        require(control[0].reported && control[1].reported && control[0].state() == "done" && control[1].state() == "done",
                "the control run without time sync did not finish:" + ns_describe(control));
        const double before = offset(synced, 80, step_at), just_after = offset(synced, step_at + 2, step_at + 8), after = offset(synced, settled, many);
        const double control_before = offset(control, 80, step_at), control_after = offset(control, settled, many);
        double worst = 0;
        for (std::uint64_t t = settled; t + 10 <= many; t += 10) worst = std::max(worst, std::abs(offset(synced, t, t + 10)));
        // What a machine stretched after the step (before it, the two give back what their start instants differed by).
        const auto stretch = [](const NsPeer& peer) {
            return static_cast<double>(peer.result.at("net_stretch_total_us") - peer.result.at("net_stretch_mark_us")) / 1000.0;
        };
        std::printf("net session:   tick clock offset (machine 0 - machine 1, in frames): %.3f before, %.3f just after the step, %.3f in ticks 300..479 "
                    "(worst 10-tick mean %.3f); after the step machine 0 stretched its ticks by %.1f ms, machine 1 by %.1f ms\n",
                    before, just_after, after, worst, stretch(synced[0]), stretch(synced[1]));
        std::printf("net session:   control without time sync: %.3f before (what the two start instants differed by, never corrected), %.3f in ticks 300..479\n",
                    control_before, control_after);
        require(std::abs(before) < 0.17, "the tick clocks were " + std::to_string(before) + " frames apart before the step");
        require(just_after - before < -0.22 && just_after - before > -0.38, "the clock step did not put machine 0 about 0.3 frame ahead: " +
                std::to_string(just_after - before));
        require(std::abs(after) < 0.15 && worst < 0.2, "time sync did not remove a constant offset of 0.3 frame: " + std::to_string(after) +
                " frames remain (worst 10-tick mean " + std::to_string(worst) + ")");
        require(control_after - control_before < -0.22, "without time sync the offset went away by itself (" + std::to_string(control_after - control_before) +
                "): the case proves nothing");
        // Nothing oscillates: the machine that was ahead gave back about the offset (10 ms, less the dead band of 3.3 ms), the other
        // one next to nothing; two machines taking turns would each have stretched far more than the offset.
        require(stretch(synced[0]) > 1.5 && stretch(synced[0]) < 12.0, "machine 0 stretched its ticks by " + std::to_string(stretch(synced[0])) +
                " ms after the step, not by about the offset of 10 ms less the dead band");
        require(stretch(synced[1]) < 2.0, "the machine that was behind stretched its ticks by " + std::to_string(stretch(synced[1])) + " ms after the step");
        require(synced[0].result.at("net_held_ticks") + synced[1].result.at("net_held_ticks") < 10, "the offset was removed by stalling, not by time sync");
    }

    // 7. A machine whose state goes wrong at frontier 95: every machine stops at the next hash frontier (100), with the frame.
    for (const auto& topology : {ns_two, ns_four}) {
        std::vector<std::string> each(topology.endpoints);
        each[topology.endpoints - 1] = "perturb=95";
        const auto peers = env.run(topology, frames, bad + " seed=51", each);
        for (std::size_t index = 0; index < peers.size(); ++index)
            require(peers[index].code == 0 && peers[index].reported && peers[index].state() == "halted" &&
                    peers[index].error().find("net session: desync at frame 100") != std::string::npos,
                    std::string(topology.name) + ": a state that went wrong at frontier 95 was not reported as a desync at frame 100 by every machine:" + ns_describe(peers));
        ns_expect_prefixes(env, "desync", peers, frames);
        // Nothing before the bad frontier was ever reported: frames 0 to 90 compared equal.
        require(peers[0].result.at("net_peer" + std::to_string(topology.endpoints - 1) + "_hash_verified_frame") == 90, "the hashes before the bad frontier were not compared");
    }
    {   // The same tape with one input of a port that nobody owns changed on one machine (frame 133): the tapes agree in
        // everything that is sent, and the hash at frame 140 finds it.
        const auto peers = env.run(ns_two, frames, "", {}, {env.tape(frames), env.tape(frames, "doctor=133")});
        for (const auto& peer : peers)
            require(peer.reported && peer.state() == "halted" && peer.error().find("desync at frame 140") != std::string::npos,
                    "a doctored tape on one machine was not found at frame 140:" + ns_describe(peers));
    }
    {   // Controls. Mutation 9 (a hash is sent at the first visit, before its inputs are confirmed) reports a desync that is
        // none; mutation 1 (mispredictions are never corrected) makes a real one, which the hash finds.
        for (const unsigned mutation : {9u, 1u}) {
            const auto peers = env.run(ns_two, frames, bad + " seed=52 mutation=" + std::to_string(mutation));
            bool desync = false;
            for (const auto& peer : peers) desync = desync || (peer.reported && peer.error().find("desync at frame") != std::string::npos);
            require(desync, "mutation " + std::to_string(mutation) + " did not end in a desync report:" + ns_describe(peers));
        }
    }

    // 8. Identity: a machine that differs is refused by every machine, before tick 0, and the message names what differs.
    {
        const struct { const char* option; const char* text; } cases[] = {
            {"rom=other", "the ROM differs"}, {"save=other", "the initial save differs"}, {"build=other", "the executable differs"},
            {"aspect=16:9", "the session pins differ"}, {"w=6", "the rollback window or the routes differ"}, {"d=2", "the input delay"},
            {"period=6000", "the tick period"}, {"k=20", "hash interval"},
        };
        for (const auto& item : cases) {
            // The odd machine is the last to start: the two that agree are waiting for it. (Machines that have refused each other
            // stop answering, so one that is started after that waits in `connecting`: the README says so.)
            const auto peers = env.run(ns_three, frames, "", {"", std::string(item.option) + " wait_ms=800", ""});
            for (std::size_t index = 0; index < peers.size(); ++index) {
                const auto& peer = peers[index];
                require(peer.code == 0 && peer.reported && peer.state() == "halted" && peer.error().find("identity mismatch with endpoint") != std::string::npos &&
                        peer.error().find(item.text) != std::string::npos && peer.result.at("head") == 0 && peer.result.at("committed_records") == 0,
                        std::string("a machine with ") + item.option + " was not refused with '" + item.text + "':" + ns_describe(peers));
                // The two that agree name the odd one; the odd one names one of them.
                require((index == 1) != (peer.error().find("with endpoint 1:") != std::string::npos), std::string(item.option) + ": the wrong endpoint is named: " + peer.error());
            }
        }
        {   // A machine that is started after the others have refused each other and stopped: they still answer, and it
            // stops with the item and the endpoint (or, had it agreed with both, on their word) instead of waiting for ever.
            const auto peers = env.run(ns_three, frames, "", {"stay_ms=4000", "rom=other stay_ms=4000", "wait_ms=1500"});
            require(peers[2].code == 0 && peers[2].reported && peers[2].state() == "halted" && peers[2].result.at("head") == 0 &&
                    (peers[2].error().find("identity mismatch with endpoint 1: the ROM differs") != std::string::npos ||
                     peers[2].error().find("endpoint 0 refused the session before the start") != std::string::npos),
                    "a machine started after the others refused each other was not told:" + ns_describe(peers));
            for (const unsigned index : {0u, 1u})
                require(peers[index].reported && peers[index].state() == "halted" && peers[index].error().find("the ROM differs") != std::string::npos,
                        "the two that differ did not refuse each other:" + ns_describe(peers));
        }
        // A build difference is allowed when every machine allows it, and only then: by a lobby's START (anybuild: the session's
        // setting, which the environment's override, absent here, must leave alone), or by the override on every machine (envbuild).
        for (const char* how : {"anybuild=1", "envbuild=1"}) {
            const auto allowed = env.run(ns_two, frames, how, {"", "build=other"});
            for (const auto& peer : allowed) // (the committed tape of the other build carries that build's identity: not loaded here)
                require(peer.code == 0 && peer.reported && peer.state() == "done" && peer.result.at("committed_records") == frames &&
                        peer.result.at("net_hashes_submitted") == frames / every + 1,
                        std::string("a build difference that every machine allows (") + how + ") was refused:" + ns_describe(allowed));
        }
        const auto half = env.run(ns_two, frames, "", {"anybuild=1", "build=other anybuild=1 rom=other"});
        require(half[0].reported && half[0].error().find("the ROM differs") != std::string::npos && half[0].error().find("executable") == std::string::npos,
                "with build differences allowed the ROM is still compared, and only the ROM is named:" + ns_describe(half));
        // One machine alone cannot decide it, whatever it was told or tells: with the same executable everywhere, the machine
        // that takes any build and the one that compares it refuse each other, and the executable is what they name.
        const auto alone = env.run(ns_two, frames, "", {"anybuild=1", ""});
        for (const auto& peer : alone)
            require(peer.code == 0 && peer.reported && peer.state() == "halted" && peer.result.at("head") == 0 && peer.error().find("the executable differs") != std::string::npos,
                    "a machine that takes any build on its own was not refused by one that compares the build:" + ns_describe(alone));
        // A lobby decides it for everybody: what its START says is what settings_for_lobby() gives the session (the field the
        // runs above set by hand), and what the run's command line would say. A START without it leaves the session strict:
        // a member that told the lobby the host's build and is another one is the "build=other" case above, refused.
        sk2::net::LobbyStart from_lobby;
        from_lobby.nonce = 77;
        from_lobby.members = 2;
        from_lobby.address[1] = sk2::net::Address{(127u << 24) | 1u, 47001};
        from_lobby.port_owner = {0, 1, sk2::net::no_owner, sk2::net::no_owner};
        const auto names_override = [](const std::vector<std::pair<std::string, std::string>>& variables) {
            for (const auto& [name, value] : variables)
                if (name == "SK2_INPUT_ALLOW_BUILD_DIFFERENCE") return value == "1";
            return false;
        };
        require(!sk2::rollback::settings_for_lobby(from_lobby, 1, 47002, "run").net.any_build && !names_override(sk2::rollback::lobby_environment(from_lobby, 1, 47002, "run")),
                "a START of one build made a session that does not compare the executable");
        from_lobby.any_build = true;
        require(sk2::rollback::settings_for_lobby(from_lobby, 1, 47002, "run").net.any_build && sk2::rollback::settings_for_lobby(from_lobby, 0, 47002, "run").net.any_build &&
                    names_override(sk2::rollback::lobby_environment(from_lobby, 1, 47002, "run")),
                "a START of different builds did not reach the session's settings on every machine");
        require(sk2::rollback::executable_item("0123abcd", "2.0.2") == "build 0123abcd 2.0.2" &&
                    sk2::net::lobby_build_of(sk2::rollback::executable_item("0123abcd", "2.0.2")) != sk2::net::lobby_build_of(sk2::rollback::executable_item("0123abce", "2.0.2")) &&
                    sk2::net::lobby_build_of(sk2::rollback::executable_item("0123abcd", "2.0.2")) != sk2::net::lobby_build_of(sk2::rollback::executable_item("0123abcd", "2.0.3")),
                "the build a lobby reports is not the session's executable item");
    }

    // 9. A machine dies at tick 100 (no goodbye): the others stop after the timeout, with its number, and their tapes are
    //    finalised prefixes. An orderly quit at frame 100 stops the others at once.
    {
        const auto died = env.run(ns_three, 600, bad + " timeout=1200 seed=61", {"", "kill=100", ""});
        require(died[1].code == 77 && !died[1].reported, "the machine that was to die did not");
        for (const unsigned index : {0u, 2u}) {
            const auto& peer = died[index];
            // Whoever notices first reports the silence; the other may hear of it from that one before its own timer runs out.
            const bool timed_out = peer.error().find("endpoint 1 timed out") != std::string::npos;
            const bool told = peer.error().find("stopped with an error") != std::string::npos;
            require(peer.code == 0 && peer.reported && peer.state() == "halted" && (timed_out || told), "a dead machine was not noticed:" + ns_describe(died));
            require(peer.result.at("committed_records") >= 90 && peer.result.at("committed_records") <= 110, "the survivors committed " +
                    std::to_string(peer.result.at("committed_records")) + " records, not about the 100 the dead machine sent");
        }
        require(died[0].error().find("timed out") != std::string::npos || died[2].error().find("timed out") != std::string::npos, "nobody reported the timeout itself");
        ns_expect_prefixes(env, "a machine died", died, 600);
        // What the survivors tell their player: the class of the failure and plain words (include/sk2_session_notice.hpp).
        for (const unsigned index : {0u, 2u}) {
            const auto& peer = died[index];
            const bool timed_out = peer.text("error_kind") == "timeout" && peer.text("notice") == "Lost the connection to player 2.";
            const bool told = peer.text("error_kind") == "peer_error" && peer.text("notice").find("stopped with an error") != std::string::npos;
            require((timed_out || told) && peer.text("notice_lines").find("Press Esc, then Quit, to close the game.") != std::string::npos,
                    "a survivor's notice is wrong: kind '" + peer.text("error_kind") + "', '" + peer.text("notice") + "'");
        }
        const auto quit = env.run(ns_three, 600, bad + " seed=62", {"", "", "quit_at=100"});
        for (const unsigned index : {0u, 1u}) {
            require(quit[index].reported && quit[index].state() == "halted" && quit[index].error().find("endpoint 2 left the session") != std::string::npos,
                    "an orderly quit did not stop the others with its number:" + ns_describe(quit));
            require(quit[index].text("error_kind") == "left" && quit[index].text("notice") == "Player 3 left the session." &&
                    quit[index].text("notice_lines").find("what was played is saved") != std::string::npos,
                    "the notice after a quit is wrong: kind '" + quit[index].text("error_kind") + "', '" + quit[index].text("notice") + "'");
        }
        require(quit[2].code == 0 && quit[2].reported && quit[2].state() == "stopped", "the machine that quit did not stop in order:" + ns_describe(quit));
        ns_expect_prefixes(env, "a machine quit", quit, 600);
    }

    // 9b. Both players start with the same player number (each lists its own address first): nothing can link, and each
    //     game says so instead of waiting in silence. A lone game says that nobody answers.
    {
        const auto same = env.run(ns_two, 600, "give_up_ms=1500", {"", "swap=1"});
        for (const auto& peer : same) {
            require(peer.reported && peer.text("seen_state") == "connecting" && peer.result.at("net_peer1_misaddressed") > 0 && peer.result.at("head") == 0,
                    "two games with the same endpoint index did not notice it:" + ns_describe(same));
            require(peer.text("notice") == "Waiting for the other player to connect" &&
                    peer.text("notice_lines").find("started with the same player number as this one") != std::string::npos,
                    "the same-index notice is wrong: '" + peer.text("notice_lines") + "'");
        }
        const auto alone = env.run(ns_two, 600, "", {"give_up_ms=800", "wait_ms=2500 give_up_ms=1"});
        require(alone[0].reported && alone[0].text("seen_state") == "connecting" && alone[0].result.at("net_peer1_misaddressed") == 0 &&
                alone[0].text("notice_lines").find("no answer yet") != std::string::npos &&
                alone[0].text("notice_lines").find("This game: player 1, listening on 127.0.0.1:") != std::string::npos,
                "a game that waits alone does not say so: '" + alone[0].text("notice_lines") + "'");
        std::printf("net session: %-44s each game reports it; a lone game reports no answer\n", "both started with the same player number");
    }

    // 10. Live devices (the fixture's fake device layer): each machine samples its own ports, one device slot per port, at
    //     tick t for frame t + d. The tapes the machines commit are equal, and are what the devices produced.
    for (const auto& topology : {ns_two, ns_pairs}) {
        const auto peers = env.run(topology, frames, bad + " source=live quit_at=200 d=2 seed=71");
        std::vector<std::vector<sk2::input::Frame>> tapes;
        for (const auto& peer : peers) {
            require(peer.code == 0 && peer.reported && (peer.state() == "stopped" || peer.state() == "halted"), "a live net session did not stop:" + ns_describe(peers));
            require(peer.result.at("committed_records") >= 150, "a live net session committed too little:" + ns_describe(peers));
            tapes.push_back(rb_load(peer.committed));
        }
        const std::size_t common = std::min(tapes[0].size(), tapes[1].size());
        for (std::size_t f = 0; f < common; ++f) {
            require(rb_same(tapes[0][f], tapes[1][f]), std::string(topology.name) + ", live: the two committed tapes differ at frame " + std::to_string(f));
            for (unsigned port = 0; port < 4; ++port) {
                // Port p is slot s of its owner; sampling call n (tick n) reads rb_frame("multi", n) for frame n + 2.
                const bool owned = topology.owners[2 * port] != '-';
                const unsigned slot = std::string(topology.owners) == "0,0,1,1" ? port % 2 : 0;
                sk2::rollback::PadInput expected;
                if (owned && f >= 2) expected = sk2::rollback::pad_of(rb_frame("multi", f - 2), slot);
                require(sk2::rollback::pad_of(tapes[0][f], port) == expected, std::string(topology.name) + ", live: port " + std::to_string(port) +
                        " of frame " + std::to_string(f) + " is not what its device produced");
            }
            require(tapes[0][f].fresh == (f != 0), "live: the frame-level fields are not the computed ones");
        }
        std::printf("net session: %-44s %zu and %zu records committed, equal and as sampled\n", (std::string(topology.name) + ", live devices").c_str(),
                    tapes[0].size(), tapes[1].size());
    }

    // 11. A prologue: the first P frames of a session are known to every machine in full. They run before the session proper,
    //     unpaced and without the network, every pad confirmed at once; the transport counts from frame P.
    {
        const std::uint64_t count = 600, P = 157; // P is no multiple of the hash interval, on purpose
        const std::string id = "prologue=frames:" + std::to_string(P);
        // 11a. Loopback, a fake clock: the prologue takes no session time, no rollback goes back into it, and the committed
        //      tape and every frontier equal the straight replay.
        {
            const auto out = env.root / "prologue-loop.txt", committed = env.root / "prologue-loop.tape";
            const auto ran = rb_exec("--rollback-child out=" + out.string() + " tape=" + env.tape(count).string() + " tape_out=" + committed.string() +
                                     " d=0,3,1,8 w=8 p=4 clock=1 period=33333 " + id, env.root / "prologue-loop.log");
            require(ran.code == 0, "the loopback session with a prologue failed:\n" + ran.output);
            const auto r = rb_parse(out);
            require(r.text.at("state") == "done" && r.at("head") == count && r.at("committed_records") == count && r.at("prologue_frames") == P &&
                    r.at("prologue_done") == 1 && r.at("prologue_hashed") == 1, "prologue, loopback: the session did not run its " + std::to_string(count) + " frames");
            rb_check_committed(env.tape(count), committed, count);
            require(rb_first_difference(env.reference(count), r, count) == -1, "prologue, loopback: a frontier differs from the straight replay");
            require(r.at("rollbacks") > 20 && r.at("first_load_frame") >= P, "prologue, loopback: " + std::to_string(r.at("rollbacks")) +
                    " rollbacks, the oldest back to frame " + std::to_string(r.at("first_load_frame")) + " (the prologue ends at " + std::to_string(P) + ")");
            require(r.at("hidden_frames") >= P, "prologue, loopback: the prologue frames were shown");
            const std::uint64_t paced_ns = (count - P) * 33'333'000ull;
            require(r.clock > paced_ns - 3 * 33'333'000ull && r.clock < paced_ns + 40 * 33'333'000ull,
                    "prologue, loopback: the session took " + std::to_string(r.clock / 1'000'000) + " ms of session time, " + std::to_string(paced_ns / 1'000'000) +
                    " ms are the frames after the prologue");
        }
        // 11b. The net feed, 2 and 3 machines on a bad link: the usual equalities, the first compared hash is frame P, and
        //      every machine reports the same state at P.
        for (const auto& topology : {ns_two, ns_three}) {
            const auto peers = env.run(topology, count, bad + " seed=81 " + id);
            const auto totals = ns_expect_clean(env, std::string(topology.name) + ", prologue of " + std::to_string(P) + " frames", peers, count, 10, P);
            for (const auto& peer : peers) {
                const auto& r = peer.result;
                require(r.at("prologue_done") == 1 && r.at("prologue_hashed") == 1 && r.at("prologue_hash") == peers[0].result.at("prologue_hash"),
                        "prologue, net: the machines report different states at the end of the prologue");
                require(r.at("first_load_frame") >= P && r.at("hidden_frames") >= P, "prologue, net: a rollback went back into the prologue, or its frames were shown");
            }
            std::printf("net session: %-44s rollbacks %4llu, none into the prologue; %llu hashes from frame %llu on\n",
                        (std::string(topology.name) + ", prologue " + std::to_string(P)).c_str(), static_cast<unsigned long long>(totals.rollbacks),
                        static_cast<unsigned long long>((count - P) / 10 + 1), static_cast<unsigned long long>(P));
        }
        // 11c. Different prologues refuse each other before the start.
        {
            const auto peers = env.run(ns_two, count, "", {id, "prologue=frames:100"});
            for (const auto& peer : peers)
                require(peer.reported && peer.state() == "halted" && peer.error().find("identity mismatch") != std::string::npos &&
                        peer.error().find("the tick period, the input delay, the input source kind, the boot tick or the prologue differs") != std::string::npos &&
                        peer.result.at("committed_records") <= P, "different prologues did not refuse each other:" + ns_describe(peers));
        }
        // 11d. A scripted prologue. A tape that does not begin with the script is refused; one that does runs, and a live
        //      session gets the script from the id alone: the machines' tapes are equal, begin with the script, and go on with
        //      what the devices produced.
        {
            const auto script = sk2::prologue::battle(2);
            require(script.size() == 764 && sk2::prologue::battle(3).size() == 783 && sk2::prologue::battle(4).size() == 795 && sk2::prologue::battle(5).empty(),
                    "the battle prologues have the wrong lengths");
            for (std::size_t f = 0; f < script.size(); ++f) {
                const bool pressed = (f >= 301 && f < 304) || (f >= 364 && f < 367) || (f >= 407 && f < 410) || (f >= 425 && f < 428) || (f >= 528 && f < 531) ||
                                     (f >= 546 && f < 549) || (f >= 579 && f < 582) || (f >= 642 && f < 645) || (f >= 700 && f < 703);
                require((script[f].pads[0].buttons != 0) == pressed && script[f].pads[1].buttons == 0 && script[f].pads[2].buttons == 0 && script[f].pads[3].buttons == 0 &&
                        script[f].fresh == !(f == 0 || (f >= 425 && f <= 441 && f % 2 == 1)) && script[f].present_mask == 15 && script[f].connected_mask == 15,
                        "battle:2: frame " + std::to_string(f) + " is not the route");
            }
            require(script[301].pads[0].buttons == 0x1000 && script[407].pads[0].buttons == 0x0400 && script[528].pads[0].buttons == 0x0100 && script[700].pads[0].buttons == 0x8000,
                    "battle:2: the wrong buttons");
            unsigned players = 9;
            std::uint64_t length = 9;
            require(sk2::prologue::parse("battle:4", players, length) && players == 4 && sk2::prologue::parse("frames:157", players, length) && players == 0 && length == 157 &&
                    !sk2::prologue::parse("battle:5", players, length) && !sk2::prologue::parse("battle:", players, length) && !sk2::prologue::parse("frames:", players, length) &&
                    !sk2::prologue::parse("frames:0", players, length) && !sk2::prologue::parse("frames:1x", players, length) && !sk2::prologue::parse("", players, length),
                    "prologue ids are parsed wrongly");
            // battle+:N is battle:N with 50 frames inserted at 367, and in them the game's unlock code on pad 0 (written out
            // here, not taken from the header): Z, B, C-Up, D-Down, stick Left, stick Right, D-Up, R, Z, A.
            {
                const std::uint16_t code_buttons[10] = {0x2000, 0x4000, 0x0008, 0x0400, 0, 0, 0x0800, 0x0010, 0x2000, 0x8000};
                const int code_x[10] = {0, 0, 0, 0, -80, 80, 0, 0, 0, 0};
                for (unsigned count = 2; count <= 4; ++count) {
                    const auto base = sk2::prologue::battle(count), plus = sk2::prologue::script("battle+:" + std::to_string(count));
                    require(plus.size() == base.size() + 50 && sk2::prologue::battle(count, true).size() == plus.size(), "battle+: the wrong length");
                    for (std::size_t f = 0; f < plus.size(); ++f) {
                        if (f < 367 || f >= 417) {
                            require(sk2::prologue::same(plus[f], base[f < 367 ? f : f - 50]), "battle+: frame " + std::to_string(f) + " is not battle's frame");
                            continue;
                        }
                        const std::size_t step = (f - 369) / 5;
                        const bool held = f >= 369 && (f - 369) % 5 < 3;
                        require(plus[f].fresh && plus[f].present_mask == 15 && plus[f].connected_mask == 15 && plus[f].pads[0].y == 0 &&
                                plus[f].pads[0].buttons == (held ? code_buttons[step] : 0) && plus[f].pads[0].x == (held ? code_x[step] : 0) &&
                                plus[f].pads[1].buttons == 0 && plus[f].pads[1].x == 0 && plus[f].pads[2].buttons == 0 && plus[f].pads[3].buttons == 0,
                                "battle+: frame " + std::to_string(f) + " is not the code");
                    }
                }
                require(sk2::prologue::script("battle+:2").size() == 814 && sk2::prologue::script("battle+:3").size() == 833 && sk2::prologue::script("battle+:4").size() == 845 &&
                        sk2::prologue::script("battle:2").size() == 764 && sk2::prologue::script("frames:5").empty() && sk2::prologue::script("battle+:5").empty() &&
                        sk2::prologue::parse("battle+:3", players, length) && players == 3 && sk2::prologue::unlocked("battle+:3") && !sk2::prologue::unlocked("battle:3") &&
                        !sk2::prologue::parse("battle+:5", players, length) && !sk2::prologue::parse("battle+:", players, length) && !sk2::prologue::parse("battle++:2", players, length) &&
                        !sk2::prologue::parse("battle+2", players, length),
                        "battle+ ids are parsed wrongly");
            }
            const auto out = env.root / "prologue-script.txt", committed = env.root / "prologue-script.tape";
            auto ran = rb_exec("--rollback-child out=" + out.string() + " tape=" + env.tape(900).string() + " tape_out=" + committed.string() + " d=0,2,0,0 prologue=battle:2",
                               env.root / "prologue-script.log");
            require(ran.code != 0 && ran.output.find("does not begin with the battle:2 prologue (first difference at frame 0)") != std::string::npos,
                    "a tape that does not begin with the script was not refused:\n" + ran.output);
            const auto& scripted = env.tape(900, "script=battle:2");
            const auto reference_out = env.root / "prologue-script-ref.txt";
            ran = rb_exec("--rollback-child scenario=ref out=" + reference_out.string() + " tape=" + scripted.string() + " frames=900", env.root / "prologue-script-ref.log");
            require(ran.code == 0, "the reference replay of the scripted tape failed:\n" + ran.output);
            const auto committed2 = env.root / "prologue-script2.tape";
            ran = rb_exec("--rollback-child out=" + out.string() + " tape=" + scripted.string() + " tape_out=" + committed2.string() + " d=0,2,0,0 prologue=battle:2",
                          env.root / "prologue-script2.log");
            require(ran.code == 0, "the session on a scripted tape failed:\n" + ran.output);
            const auto r = rb_parse(out);
            require(r.text.at("state") == "done" && r.at("head") == 900 && r.at("prologue_frames") == 764 && r.at("prologue_done") == 1 && r.at("first_load_frame") >= 764,
                    "the session on a scripted tape did not run through");
            rb_check_committed(scripted, committed2, 900);
            require(rb_first_difference(rb_parse(reference_out), r, 900) == -1, "scripted prologue: a frontier differs from the straight replay");
            // The same with battle+:2: its own tape runs (814 frames of prologue); under the other id either tape is refused
            // at the first frame of the code.
            const auto& unlocked_tape = env.tape(900, "script=battle+:2");
            const auto committed3 = env.root / "prologue-script3.tape";
            ran = rb_exec("--rollback-child out=" + out.string() + " tape=" + unlocked_tape.string() + " tape_out=" + committed3.string() + " d=0,2,0,0 prologue=battle+:2",
                          env.root / "prologue-script3.log");
            require(ran.code == 0, "the session on a battle+ tape failed:\n" + ran.output);
            const auto r3 = rb_parse(out);
            require(r3.text.at("state") == "done" && r3.at("head") == 900 && r3.at("prologue_frames") == 814 && r3.at("prologue_done") == 1 && r3.at("first_load_frame") >= 814,
                    "the session on a battle+ tape did not run through");
            rb_check_committed(unlocked_tape, committed3, 900);
            ran = rb_exec("--rollback-child out=" + out.string() + " tape=" + unlocked_tape.string() + " tape_out=" + (env.root / "prologue-script4.tape").string() +
                          " d=0,2,0,0 prologue=battle:2", env.root / "prologue-script4.log");
            require(ran.code != 0 && ran.output.find("does not begin with the battle:2 prologue (first difference at frame 369)") != std::string::npos,
                    "a battle+ tape was not refused under battle:2:\n" + ran.output);
            ran = rb_exec("--rollback-child out=" + out.string() + " tape=" + scripted.string() + " tape_out=" + (env.root / "prologue-script5.tape").string() +
                          " d=0,2,0,0 prologue=battle+:2", env.root / "prologue-script5.log");
            require(ran.code != 0 && ran.output.find("does not begin with the battle+:2 prologue (first difference at frame 369)") != std::string::npos,
                    "a battle tape was not refused under battle+:2:\n" + ran.output);

            const auto peers = env.run(ns_two, frames, bad + " source=live prologue=battle:2 quit_at=1000 d=2 seed=83");
            std::vector<std::vector<sk2::input::Frame>> tapes;
            for (const auto& peer : peers) {
                require(peer.code == 0 && peer.reported && (peer.state() == "stopped" || peer.state() == "halted"), "a live net session with a prologue did not stop:" + ns_describe(peers));
                require(peer.result.at("committed_records") >= 950 && peer.result.at("prologue_done") == 1 &&
                        peer.result.at("prologue_hash") == peers[0].result.at("prologue_hash"), "a live net session with a prologue committed too little:" + ns_describe(peers));
                tapes.push_back(rb_load(peer.committed));
            }
            const std::size_t common = std::min(tapes[0].size(), tapes[1].size());
            for (std::size_t f = 0; f < common; ++f) {
                require(rb_same(tapes[0][f], tapes[1][f]), "live with a prologue: the two committed tapes differ at frame " + std::to_string(f));
                if (f < script.size()) {
                    require(sk2::prologue::same(tapes[0][f], script[f]), "live with a prologue: frame " + std::to_string(f) + " of the tape is not the script");
                    continue;
                }
                // After the prologue: sampling call n (tick P + n) reads rb_frame("multi", n) for frame P + n + 2; the two frames between are neutral.
                for (unsigned port = 0; port < 2; ++port) {
                    sk2::rollback::PadInput expected;
                    if (f >= script.size() + 2) expected = sk2::rollback::pad_of(rb_frame("multi", f - script.size() - 2), 0);
                    require(sk2::rollback::pad_of(tapes[0][f], port) == expected, "live with a prologue: port " + std::to_string(port) + " of frame " + std::to_string(f) +
                            " is not what its device produced");
                }
                require(tapes[0][f].fresh, "live with a prologue: a frame after the prologue is not fresh");
            }
            std::printf("net session: %-44s %zu and %zu records committed, equal: the script, then as sampled\n", "2 machines, live devices, prologue battle:2",
                        tapes[0].size(), tapes[1].size());
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        rb_self = argv[0];
        const std::string mode = argc > 1 ? argv[1] : "";
        for (int index = 2; index < argc; ++index) {
            const std::string argument = argv[index];
            const auto equals = argument.find('=');
            require(equals != std::string::npos, "a child argument needs key=value");
            rb_kv[argument.substr(0, equals)] = argument.substr(equals + 1);
        }
        if (mode == "--net-child") ns_child();
        else if (mode == "--net-tape") ns_tape_child();
        else if (mode == "--net-scheduler") ns_scheduler_child();
        else if (mode == "--rollback-child") rollback_child();
        else if (mode.empty()) {
            ns_fast_hash();
            ns_settings();
            ns_case();
            std::cout << "net session tests passed\n";
        } else {
            throw std::runtime_error("unknown mode " + mode);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "net session test: " << error.what() << '\n';
        return 1;
    }
}
