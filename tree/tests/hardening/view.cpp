// Own view settings and local Battle spectator controls. No frontend, renderer or game runtime is linked.
#include "sk2_view.hpp"
#include "sk2_session_pins.hpp"
#include "sk2_spectate.hpp"

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace view = sk2::view;
namespace spectate = sk2::spectate;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }
void put_environment(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1); else unsetenv(name);
#endif
}

const char* const mode_names[] = {"SK2_INPUT_RECORD", "SK2_INPUT_REPLAY", "SK2_ROLLBACK_SESSION", "SK2_FRAME_STEP"};
const char* const setting_names[] = {"SK2_VIEW", "SK2_VIEW_PORT", "SK2_VIEW_FOV", "SK2_VIEW_RESOLUTION"};
struct Started { bool refused = false; std::string error; };
Started start_with(std::initializer_list<std::pair<const char*, const char*>> environment) {
    for (const char* name : mode_names) put_environment(name, nullptr);
    for (const char* name : setting_names) put_environment(name, nullptr);
    for (const auto& [name, value] : environment) put_environment(name, value);
    Started result;
    try { view::start(); } catch (const std::runtime_error& error) { result.refused = true; result.error = error.what(); }
    return result;
}
bool refused(const char* a, const char* b, const char* c, const char* d, const char* name) {
    try { view::parse(a, b, c, d); } catch (const std::runtime_error& error) { return contains(error.what(), name); }
    return false;
}

void spellings() {
    const view::Settings defaults = view::parse(nullptr, nullptr, nullptr, nullptr);
    require(defaults.mode == view::Mode::split && defaults.port == -1 && defaults.reference_fov && defaults.supersample,
            "the defaults are not split / auto / auto / auto");
    require(view::parse("split", "auto", "auto", "auto").mode == view::Mode::split, "split was not accepted");
    const view::Settings own = view::parse("own", "3", "guest", "plain");
    require(own.mode == view::Mode::own && own.port == 3 && !own.reference_fov && !own.supersample, "own / 3 / guest / plain was not taken");
    for (int port = 0; port < 4; port++) {
        const std::string text = std::to_string(port);
        require(view::parse("own", text.c_str(), nullptr, nullptr).port == port, "port " + text + " was not taken");
    }
    for (const char* bad : {"", "Own", "OWN", "own ", " own", "1", "pane", "split,own"})
        require(refused(bad, nullptr, nullptr, nullptr, "SK2_VIEW must be"), std::string("malformed view accepted: '") + bad + "'");
    for (const char* bad : {"", "4", "-1", "01", "1 ", "a", "auto ", "Auto", "0,1"})
        require(refused("own", bad, nullptr, nullptr, "SK2_VIEW_PORT must be"), std::string("malformed port accepted: '") + bad + "'");
    for (const char* bad : {"", "70", "Guest", "wide"})
        require(refused("own", nullptr, bad, nullptr, "SK2_VIEW_FOV must be"), std::string("malformed fov accepted: '") + bad + "'");
    for (const char* bad : {"", "2x", "Plain", "native"})
        require(refused("own", nullptr, nullptr, bad, "SK2_VIEW_RESOLUTION must be"), std::string("malformed resolution accepted: '") + bad + "'");
}

void startup() {
    // Nothing set: split, in plain play and in every tape run.
    view::set({view::Mode::own, 2, false, false});
    require(!start_with({}).refused && !view::own() && view::get().port == -1, "plain play did not start as split");
    for (const char* mode : {"SK2_INPUT_RECORD", "SK2_INPUT_REPLAY", "SK2_ROLLBACK_SESSION"}) {
        const auto plain = start_with({{mode, "1"}});
        require(!plain.refused && !view::own(), std::string(mode) + " alone turned own view on");
        const auto split = start_with({{mode, "1"}, {"SK2_VIEW", "split"}});
        require(!split.refused && !view::own(), std::string(mode) + " with SK2_VIEW=split turned own view on");
        // Own view in a tape run, with and without the other settings.
        const auto own = start_with({{mode, "1"}, {"SK2_VIEW", "own"}});
        require(!own.refused && view::own() && view::get().port == -1 && view::get().reference_fov && view::get().supersample,
                std::string(mode) + " with SK2_VIEW=own was not taken with the defaults");
        require(std::string(view::mode_text()) == "own" && std::string(view::fov_text()) == "auto" &&
                std::string(view::resolution_text()) == "auto", "the setting texts differ from the settings");
        const auto full = start_with({{mode, "1"}, {"SK2_VIEW", "own"}, {"SK2_VIEW_PORT", "1"}, {"SK2_VIEW_FOV", "guest"},
                                      {"SK2_VIEW_RESOLUTION", "plain"}});
        require(!full.refused && view::own() && view::get().port == 1 && !view::get().reference_fov && !view::get().supersample,
                std::string(mode) + " with all four settings was not taken");
        // The other settings need the mode.
        for (const auto& [name, value] : {std::pair{"SK2_VIEW_PORT", "0"}, std::pair{"SK2_VIEW_FOV", "guest"},
                                          std::pair{"SK2_VIEW_RESOLUTION", "plain"}}) {
            const auto alone = start_with({{mode, "1"}, {name, value}});
            require(alone.refused && contains(alone.error, name) && contains(alone.error, "requires SK2_VIEW=own"),
                    std::string(name) + " without SK2_VIEW=own was accepted");
            const auto with_split = start_with({{mode, "1"}, {"SK2_VIEW", "split"}, {name, value}});
            require(with_split.refused && contains(with_split.error, "requires SK2_VIEW=own"),
                    std::string(name) + " with SK2_VIEW=split was accepted");
        }
        const auto bad = start_with({{mode, "1"}, {"SK2_VIEW", "mine"}});
        require(bad.refused && contains(bad.error, "SK2_VIEW must be"), "a malformed SK2_VIEW was accepted in a tape run");
    }
    // Own view outside a tape run is refused (the picture's layout is not pinned there); a refusal leaves the settings alone.
    view::set({});
    for (const bool stepping : {false, true}) {
        const auto outside = stepping ? start_with({{"SK2_FRAME_STEP", "1"}, {"SK2_VIEW", "own"}}) : start_with({{"SK2_VIEW", "own"}});
        require(outside.refused && contains(outside.error, "SK2_VIEW=own requires") && !view::own(), "own view was accepted in plain play");
    }
    const auto malformed = start_with({{"SK2_VIEW", "mine"}});
    require(malformed.refused && contains(malformed.error, "SK2_VIEW must be"), "a malformed SK2_VIEW was accepted in plain play");
    // An empty value is an unset one, as for every other setting.
    const auto empty = start_with({{"SK2_INPUT_REPLAY", "t"}, {"SK2_VIEW", ""}, {"SK2_VIEW_PORT", ""}});
    require(!empty.refused && !view::own(), "empty settings were not treated as unset");
    for (const char* name : mode_names) put_environment(name, nullptr);
    for (const char* name : setting_names) put_environment(name, nullptr);
}

// Local, not identity: starting own view neither reads nor changes the session pins (what peers must agree on).
void pins_are_untouched() {
    namespace pins = sk2::session_pins;
    const pins::Pins before{32, 9, pins::HudAspect::clamp16x9, true};
    pins::set(before);
    pins::set_active(true);
    const std::string aspect = pins::aspect_text();
    require(!start_with({{"SK2_ROLLBACK_SESSION", "1"}, {"SK2_VIEW", "own"}, {"SK2_VIEW_PORT", "2"}}).refused, "own view was refused");
    require(pins::active() && pins::aspect_text() == aspect && pins::get().hud == before.hud && pins::get().vertical_split,
            "starting own view changed the session pins");
    require(start_with({{"SK2_VIEW", "own"}}).refused && pins::aspect_text() == aspect, "a refused start changed the session pins");
    for (const char* name : mode_names) put_environment(name, nullptr);
    for (const char* name : setting_names) put_environment(name, nullptr);
    pins::set({});
    pins::set_active(false);
    view::set({});
}

// A word-swizzled Battle in the low part of guest memory. Keep the fixture independent of the reader's offsets.
struct Battle {
    static constexpr std::uint32_t session = 0x80020000, gs = 0x80021000, task = 0x80022000,
                                   players = 0x80030000, scheduler = 0x800A2D70;
    std::vector<std::uint8_t> ram;
    spectate::Controls controls;
    int local;
    std::uint64_t frontier = 100;

    void word(std::uint32_t address, std::uint32_t value) {
        std::memcpy(ram.data() + (address - 0x80000000u), &value, sizeof(value));
    }
    void byte(std::uint32_t address, std::uint8_t value) { ram[(address - 0x80000000u) ^ 3] = value; }
    void cpu(int port) { byte(players + 0xBE8 * port + 0xBDA, 1); }
    void finish(int port, bool done = true) { word(players + 0xBE8 * port + 0xB84, done ? 0x80001 : 1); }

    Battle(int humans, int port) : ram(0xB0000), local(port) {
        word(0x800AFE8C, session);
        byte(session + 4, 1);
        byte(session + 8, humans);
        byte(scheduler + 0x18, 1);
        word(scheduler + 0x10, 0x8003F368);
        word(scheduler + 0x28, gs);
        word(scheduler + 0x30, task);
        word(scheduler + 0x48, 1u << 16); // one task (big-endian halfword)
        byte(task + 0x0E, 1);
        word(task + 0x20, 0x800B7B7C);
        byte(gs + 0x7A, 8);
        byte(gs + 0x5D, humans);
        byte(gs + 0x5E, 4);
        byte(gs + 0x5F, humans);
        word(gs + 0x10, players);
        for (int i = humans; i < 4; ++i) cpu(i);
        controls.start(1u << port, -1);
    }
    int tick(bool z) {
        controls.sample(ram.data(), frontier, z);
        controls.settle(ram.data(), frontier++);
        return spectate::view_port(local);
    }
};

void spectator_cycle() {
    for (int humans : {2, 3, 4}) {
        for (int local = 0; local < humans; ++local) {
            Battle b(humans, local);
            require(spectate::battle_players(b.ram.data(), local) == Battle::players, "live Battle not recognized before finish");
            require(b.tick(true) == local, "Z changed camera before local finish");
            b.finish(local);
            require(b.tick(true) == local && b.tick(false) == local, "holding Z across the finish started spectating");
            for (int i = 0; i < humans; ++i) {
                const int target = (local + 1 + i % (humans - 1)) % humans;
                require(b.tick(true) == target, "Z did not cycle in human port order");
                require(b.tick(true) == target && b.tick(false) == target, "a held or released Z changed camera");
                for (int other = -1; other < 4; ++other)
                    if (other != local) require(spectate::view_port(other) == other, "spectating redirected another port");
            }
        }
    }
}

void spectator_lifecycle() {
    Battle b(4, 1);
    b.finish(1);
    b.finish(2);
    require(b.tick(true) == 3, "selected a finished opponent");
    b.finish(3);
    require(b.tick(true) == 0, "did not follow the remaining racer when the target finished");
    b.finish(0);
    require(b.tick(false) == 1, "all-finished race retained a spectator pane");

    b.finish(0, false);
    b.finish(2, false);
    b.cpu(2);
    require(b.tick(true) == 0, "selected a CPU-controlled port");
    b.word(Battle::scheduler + 0x10, 0x80040468);
    require(b.tick(true) == 1 && !spectate::battle_players(b.ram.data(), 1), "results retained the race view");
    b.word(Battle::scheduler + 0x10, 0x8003F368);
    b.finish(1, false);
    require(b.tick(true) == 1, "a new race inherited the previous pane");
    b.finish(1);
    require(b.tick(true) == 1, "a held press was replayed after results");
    b.tick(false);
    b.byte(Battle::gs + 0x76, 1);
    require(b.tick(true) == 1, "pause menu input changed pane");
    b.byte(Battle::gs + 0x76, 0);
    require(b.tick(true) == 1, "unpausing replayed a held press");
    b.tick(false);
    require(b.tick(true) == 0, "new race could not enter spectator mode");
    b.finish(1, false);
    require(b.tick(false) == 1, "a withdrawn local finish retained a spectator pane");
}

void spectator_rollback() {
    Battle b(4, 0);
    const auto* memory = b.ram.data();
    b.finish(0);
    b.controls.sample(memory, 100, true);
    b.controls.settle(memory, 99);
    require(spectate::view_port(0) == 0, "a predicted finish switched panes before confirmation");
    b.finish(0, false);
    b.controls.revisit(memory, 100);
    b.finish(0);
    b.controls.settle(memory, 101);
    require(spectate::view_port(0) == 0, "a later finish consumed a press invalidated by rollback");
    b.controls.sample(memory, 102, false);
    b.controls.sample(memory, 103, true);
    b.controls.revisit(memory, 103);
    b.controls.revisit(memory, 103);
    b.controls.settle(memory, 103);
    require(spectate::view_port(0) == 1, "resimulation lost or multiplied a valid press");
    b.controls.sample(memory, 104, false);
    b.controls.revisit(memory, 103);
    b.controls.settle(memory, 104);
    require(spectate::view_port(0) == 1, "rollback after release replayed a consumed press");
    b.controls.sample(memory, 105, true);
    b.controls.settle(memory, 105);
    require(spectate::view_port(0) == 2, "rollback prevented a subsequent press");

    b.controls.start(1, -1);
    b.controls.sample(memory, 110, true);
    b.controls.sample(memory, 111, false);
    b.controls.sample(memory, 112, true);
    b.controls.settle(memory, 109);
    b.controls.settle(memory, 112);
    require(spectate::view_port(0) == 2, "distinct presses during a confirmation delay were merged");
    b.controls.start(1, -1);
    b.controls.sample(memory, 120, true);
    b.word(Battle::scheduler + 0x10, 0x80040468);
    b.controls.settle(memory, 119);
    b.word(Battle::scheduler + 0x10, 0x8003F368);
    b.controls.settle(memory, 120);
    require(spectate::view_port(0) == 0, "pending spectator press survived results");
}

void spectator_guards() {
    Battle b(3, 1);
    b.finish(1);
    b.controls.start(0b011, -1);
    require(b.tick(true) == 1, "ambiguous auto view chose a controller");
    b.controls.start(0b001, 1);
    require(b.tick(true) == 1, "explicit remote pane became locally controlled");
    b.controls.start(0b011, 1);
    require(b.tick(true) == 2, "explicit local pane with multiple controllers was ignored");
    b.controls.clear();
    require(spectate::view_port(1) == 1, "session shutdown retained a spectator pane");
    const auto players = [&] { return spectate::battle_players(b.ram.data(), 1); };
    require(!spectate::battle_players(b.ram.data(), 3), "CPU slot accepted as local");
    b.byte(Battle::session + 4, 2);
    require(!players(), "demo accepted as Battle");
    b.byte(Battle::session + 4, 1);
    b.byte(Battle::gs + 0x7A, 9);
    require(!players(), "training accepted as Battle");
    b.byte(Battle::gs + 0x7A, 8);
    b.word(Battle::task + 4, Battle::task);
    require(!players(), "cyclic task list identified a race");
    b.word(Battle::task + 4, 0);
    b.word(Battle::gs + 0x10, 0x80FFFFFC);
    require(!players(), "truncated guest player array accepted");
    b.word(Battle::gs + 0x10, Battle::players);
    b.cpu(1);
    require(!players(), "CPU-controlled local slot accepted");
}

void report_round_trip() {
    view::Report written;
    written.port = 2;
    written.source = view::PortSource::session;
    written.view_frames = 700;
    written.whole_frames = 1100;
    written.held_frames = 3;
    written.rect[0] = 0.5f; written.rect[1] = 0.0f; written.rect[2] = 1.0f; written.rect[3] = 0.4958f;
    written.zoom = 2.04f;
    written.scale = 2;
    written.skipped_draws = 231;
    written.moved_draws = 7;
    view::report(written);
    const view::Report read = view::report();
    require(read.port == 2 && read.source == view::PortSource::session && read.view_frames == 700 && read.whole_frames == 1100 &&
            read.held_frames == 3 && read.rect[0] == 0.5f && read.rect[3] == 0.4958f && read.zoom == 2.04f && read.scale == 2 &&
            read.skipped_draws == 231 && read.moved_draws == 7, "the report did not come back as written");
    require(std::string(view::source_text(view::PortSource::none)) == "none" &&
            std::string(view::source_text(view::PortSource::setting)) == "setting" &&
            std::string(view::source_text(view::PortSource::session)) == "session", "the port source texts are wrong");
    view::report({});
    // The tags the renderer is told to look for are the ones the race patches emit (patches/transform_ids.h).
    require(view::race_player_projection_id == 0x1000 && view::race_player_parent_projection_id == 0x1005,
            "the projection ids differ from patches/transform_ids.h");
}
} // namespace

int main() {
    try {
        spellings();
        startup();
        pins_are_untouched();
        report_round_trip();
        spectator_cycle();
        spectator_lifecycle();
        spectator_rollback();
        spectator_guards();
        std::cout << "own view and spectator tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "own view test failed: " << error.what() << '\n';
        return 1;
    }
}
