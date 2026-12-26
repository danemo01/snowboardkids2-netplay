// Windows: SDL2/SDL_main.h would rename main to SDL_main (the game defines SDL_MAIN_HANDLED too).
#define SDL_MAIN_HANDLED
// The session pins (sk2_session_pins.hpp) through the real exports of src/game/recomp_api.cpp. recomp_api.cpp is compiled
// as it is; every host service it reads (window size, graphics configuration, the configuration menu, the frame-step mode
// flag, input devices) is a recording fake defined here. Checked:
//   - plain play (no tape is recorded, no inputs are replayed or served): the three exports return the live values,
//     exactly as before the pins existed;
//   - a tape run (recording, replay or session): they return the pinned values whatever the fake window and configuration
//     say, and do not read them;
//   - an 800x600 (4:3) window returns the bit pattern of `original` with either aspect option, which is the default pin;
//   - the setting grammar, which runs count as tape runs, the startup refusals, and the one console line of a recording.
#include "recomp_api.h"
#include "sk2_session_pins.hpp"
#include "zelda_config.h"
#include "zelda_sound.h"
#include "librecomp/overlays.hpp"
#include "recompinput/input_state.h"
#include "recompinput/players.h"
#include "recompui/recompui.h"
#include "recompui/renderer.h"
#include "ultramodern/config.hpp"
#include "ultramodern/ultramodern.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

// ---- recording fakes for everything recomp_api.cpp links against --------------------------------------------------------
namespace {
struct Fake {
    bool served = false;                // ultramodern::frame_step::replay_inputs()
    int width = 800, height = 600;      // recompui::get_window_size
    ultramodern::renderer::GraphicsConfig graphics{};
    bool vertical_split = true;         // the configuration menu
    unsigned window_reads = 0, graphics_reads = 0, split_reads = 0;
} fake;
[[noreturn]] void unexpected(const char* name) { throw std::runtime_error(std::string("unexpected host call: ") + name); }
} // namespace

bool ultramodern::frame_step::replay_inputs() noexcept { return fake.served; }
void recompui::get_window_size(int& width, int& height) { ++fake.window_reads; width = fake.width; height = fake.height; }
const ultramodern::renderer::GraphicsConfig& ultramodern::renderer::get_graphics_config() { ++fake.graphics_reads; return fake.graphics; }
bool zelda64::get_vertical_2p_split_screen_enabled() { ++fake.split_reads; return fake.vertical_split; }

void recompinput::poll_inputs() { unexpected("poll_inputs"); }
void recompinput::get_gyro_deltas(int, float*, float*) { unexpected("get_gyro_deltas"); }
void recompinput::get_mouse_deltas(float*, float*) { unexpected("get_mouse_deltas"); }
void recompinput::get_right_analog(int, float*, float*) { unexpected("get_right_analog"); }
void recompinput::set_right_analog_suppressed(bool) { unexpected("set_right_analog_suppressed"); }
void recompinput::players::request_game_player_count(size_t) { unexpected("request_game_player_count"); }
std::chrono::high_resolution_clock::duration ultramodern::time_since_start() { unexpected("time_since_start"); }
float ultramodern::get_resolution_scale() { unexpected("get_resolution_scale"); }
uint32_t ultramodern::get_target_framerate(uint32_t) { unexpected("get_target_framerate"); }
void ultramodern::quit() { unexpected("quit"); }
int zelda64::get_bgm_volume() { unexpected("get_bgm_volume"); }
int zelda64::get_sfx_volume() { unexpected("get_sfx_volume"); }
int zelda64::get_voice_volume() { unexpected("get_voice_volume"); }
bool zelda64::get_low_health_beeps_enabled() { unexpected("get_low_health_beeps_enabled"); }
zelda64::TargetingMode zelda64::get_targeting_mode() { unexpected("get_targeting_mode"); }
zelda64::FilmGrainMode zelda64::get_film_grain_mode() { unexpected("get_film_grain_mode"); }
zelda64::AimInvertMode zelda64::get_invert_y_axis_mode() { unexpected("get_invert_y_axis_mode"); }
zelda64::RadioBoxMode zelda64::get_radio_comm_box_mode() { unexpected("get_radio_comm_box_mode"); }
zelda64::AimInvertMode zelda64::get_analog_camera_invert_mode() { unexpected("get_analog_camera_invert_mode"); }
bool recompui::renderer::RT64HighPrecisionFBEnabled() { unexpected("RT64HighPrecisionFBEnabled"); }
extern "C" void load_overlays(uint32_t, int32_t, uint32_t) { unexpected("load_overlays"); }

namespace {
using ultramodern::renderer::AspectRatio;
using ultramodern::renderer::HUDRatioMode;
namespace pins = sk2::session_pins;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
std::uint32_t bits(float value) { std::uint32_t result; std::memcpy(&result, &value, sizeof result); return result; }
const float original = 4.0f / 3.0f; // what every guest call site passes (patches/: ORIGINAL_ASPECT)

// The exports, called the way recompiled guest code calls them: float argument in f12, result in f0 / v0.
float export_aspect(float argument) {
    recomp_context ctx{};
    ctx.f12.fl = argument;
    recomp_get_target_aspect_ratio(nullptr, &ctx);
    return ctx.f0.fl;
}
float export_hud_aspect(float argument) {
    recomp_context ctx{};
    ctx.f12.fl = argument;
    recomp_get_target_hud_aspect_ratio(nullptr, &ctx);
    return ctx.f0.fl;
}
std::int32_t export_split() {
    recomp_context ctx{};
    ctx.r2 = 0x5555;
    recomp_get_vertical_2p_split_screen_enabled(nullptr, &ctx);
    return static_cast<std::int32_t>(ctx.r2);
}
void same(float got, float wanted, const std::string& where) {
    require(bits(got) == bits(wanted), where + ": got " + std::to_string(got) + ", expected " + std::to_string(wanted));
}

// The live rules, written out independently of recomp_api.cpp.
float live_aspect(int width, int height, AspectRatio option) {
    if (option != AspectRatio::Expand || height <= 0) return original;
    return std::max(static_cast<float>(width) / static_cast<float>(height), original);
}
float live_hud(int width, int height, AspectRatio option, HUDRatioMode mode) {
    const float expanded = live_aspect(width, height, option);
    if (mode == HUDRatioMode::Clamp16x9) return std::min(expanded, 16.0f / 9.0f);
    if (mode == HUDRatioMode::Full) return expanded;
    return original;
}

struct Window { int width, height; };
const std::vector<Window> windows = {{800, 600}, {640, 480}, {1920, 1080}, {2560, 1080}, {3440, 1440}, {1280, 1024}, {600, 800}, {1920, 0}, {1, 1}};
const AspectRatio aspect_options[] = {AspectRatio::Original, AspectRatio::Expand, AspectRatio::Manual};
const HUDRatioMode hud_modes[] = {HUDRatioMode::Original, HUDRatioMode::Clamp16x9, HUDRatioMode::Full};

void live_mode() {
    fake.served = false;
    pins::set_active(false);
    pins::set({1, 1, pins::HudAspect::full, false}); // pins that would be visible if they were consulted
    for (const auto& window : windows) for (const auto option : aspect_options) for (const auto mode : hud_modes) {
        fake.width = window.width; fake.height = window.height;
        fake.graphics.ar_option = option; fake.graphics.hr_option = mode;
        const std::string where = "live " + std::to_string(window.width) + "x" + std::to_string(window.height);
        const unsigned reads = fake.window_reads;
        same(export_aspect(original), live_aspect(window.width, window.height, option), where + " aspect");
        require(fake.window_reads == reads + 1, where + ": the live aspect did not read the window");
        same(export_hud_aspect(original), live_hud(window.width, window.height, option, mode), where + " hud aspect");
    }
    for (const bool vertical : {true, false}) {
        fake.vertical_split = vertical;
        require(export_split() == (vertical ? 1 : 0), "live split direction");
    }
    // The claim behind the default pin: a 4:3 window gives exactly `original` with either option.
    fake.width = 800; fake.height = 600;
    for (const auto option : aspect_options) {
        fake.graphics.ar_option = option;
        require(bits(export_aspect(original)) == bits(original), "an 800x600 window does not return the bits of the original ratio");
        for (const auto mode : hud_modes) {
            fake.graphics.hr_option = mode;
            require(bits(export_hud_aspect(original)) == bits(original), "an 800x600 window does not return the original HUD ratio");
        }
    }
}

void pinned_mode() {
    fake.served = true; // only recomp_set_game_player_count reads this; the pins have their own flag
    pins::set_active(true);
    struct Case { pins::Pins pins; float aspect, hud; };
    const float wide = 16.0f / 9.0f, ultrawide = 64.0f / 27.0f;
    const std::vector<Case> cases = {
        {{}, original, original},                                             // the defaults
        {{4, 3, pins::HudAspect::full, true}, original, original},
        {{5, 4, pins::HudAspect::full, true}, original, original},            // narrower than original: never below it
        {{16, 9, pins::HudAspect::original, true}, wide, original},
        {{16, 9, pins::HudAspect::clamp16x9, true}, wide, wide},
        {{16, 9, pins::HudAspect::full, true}, wide, wide},
        {{64, 27, pins::HudAspect::original, true}, ultrawide, original},
        {{64, 27, pins::HudAspect::clamp16x9, true}, ultrawide, wide},
        {{64, 27, pins::HudAspect::full, true}, ultrawide, ultrawide},
        {{1920, 1080, pins::HudAspect::full, false}, wide, wide},
    };
    for (std::size_t index = 0; index < cases.size(); ++index) {
        pins::set(cases[index].pins);
        for (const auto& window : windows) for (const auto option : aspect_options) for (const auto mode : hud_modes) {
            fake.width = window.width; fake.height = window.height;
            fake.graphics.ar_option = option; fake.graphics.hr_option = mode;
            fake.vertical_split = !cases[index].pins.vertical_split; // the menu says the opposite
            const unsigned window_reads = fake.window_reads, graphics_reads = fake.graphics_reads, split_reads = fake.split_reads;
            const std::string where = "pinned case " + std::to_string(index) + " with window " + std::to_string(window.width) + "x" +
                                      std::to_string(window.height);
            same(export_aspect(original), cases[index].aspect, where + " aspect");
            same(export_hud_aspect(original), cases[index].hud, where + " hud aspect");
            require(export_split() == (cases[index].pins.vertical_split ? 1 : 0), where + " split direction");
            require(fake.window_reads == window_reads && fake.graphics_reads == graphics_reads && fake.split_reads == split_reads,
                    where + ": a pinned export read the window or the live configuration");
        }
    }
    // A pinned W:H is evaluated like a W x H window with the Expand option.
    for (const auto& window : windows) {
        if (window.height <= 0) continue;
        pins::set({static_cast<unsigned>(window.width), static_cast<unsigned>(window.height), pins::HudAspect::full, true});
        same(export_aspect(original), live_aspect(window.width, window.height, AspectRatio::Expand), "pinned W:H against the live rule");
        same(export_hud_aspect(original), live_hud(window.width, window.height, AspectRatio::Expand, HUDRatioMode::Full), "pinned full HUD");
    }
    // `original` follows the argument, as the live Original option does.
    pins::set({});
    same(export_aspect(1.5f), 1.5f, "pinned original with another argument");
}

bool refused(const char* aspect, const char* hud, const char* split, const char* name) {
    try { pins::parse(aspect, hud, split); } catch (const std::runtime_error& error) {
        return std::string(error.what()).find(name) != std::string::npos;
    }
    return false;
}
void put_environment(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1); else unsetenv(name);
#endif
}

// One startup with the given mode variables set (the others cleared); the console text start() wrote is captured.
const char* const mode_names[] = {"SK2_INPUT_RECORD", "SK2_INPUT_REPLAY", "SK2_ROLLBACK_SESSION", "SK2_FRAME_STEP"};
const char* const setting_names[] = {"SK2_SESSION_ASPECT", "SK2_SESSION_HUD_ASPECT", "SK2_SESSION_2P_SPLIT"};
struct Started { bool refused = false; std::string error, console; };
Started start_with(std::initializer_list<std::pair<const char*, const char*>> environment) {
    for (const char* name : mode_names) put_environment(name, nullptr);
    for (const char* name : setting_names) put_environment(name, nullptr);
    for (const auto& [name, value] : environment) put_environment(name, value);
    Started result;
    std::FILE* console = std::tmpfile();
    require(console != nullptr, "cannot create a temporary console file");
    try { pins::start(console); } catch (const std::runtime_error& error) { result.refused = true; result.error = error.what(); }
    std::rewind(console);
    char buffer[512];
    std::size_t got;
    while ((got = std::fread(buffer, 1, sizeof buffer, console)) != 0) result.console.append(buffer, got);
    std::fclose(console);
    return result;
}
bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

void settings() {
    const auto parsed = pins::parse("16:9", "clamp16x9", "horizontal");
    require(parsed.aspect_width == 16 && parsed.aspect_height == 9 && parsed.hud == pins::HudAspect::clamp16x9 && !parsed.vertical_split,
            "valid settings were not parsed");
    const auto defaults = pins::parse(nullptr, nullptr, nullptr);
    require(defaults.aspect_width == 0 && defaults.aspect_height == 0 && defaults.hud == pins::HudAspect::original && defaults.vertical_split,
            "the defaults are not original / original / vertical");
    const auto spelled = pins::parse("original", "original", "vertical");
    require(spelled.aspect_height == 0 && spelled.hud == pins::HudAspect::original && spelled.vertical_split, "the spelled-out defaults differ");
    require(pins::parse("65535:1", "full", nullptr).aspect_width == 65535, "the largest dimension was refused");
    for (const char* bad : {"", "16x9", "16:", ":9", "0:9", "16:0", "016:9", "16:09", "1.5", "65536:1", "-16:9", "16:9 ", " 16:9", "16:9:1",
                            "Original", "4/3", "1e3:1"})
        require(refused(bad, nullptr, nullptr, "SK2_SESSION_ASPECT"), std::string("malformed aspect accepted: '") + bad + "'");
    for (const char* bad : {"", "Clamp16x9", "16:9", "clamp", "Full", "0"})
        require(refused(nullptr, bad, nullptr, "SK2_SESSION_HUD_ASPECT"), std::string("malformed HUD aspect accepted: '") + bad + "'");
    for (const char* bad : {"", "Vertical", "v", "1", "horizontal ", "side-by-side"})
        require(refused(nullptr, nullptr, bad, "SK2_SESSION_2P_SPLIT"), std::string("malformed split accepted: '") + bad + "'");
}

void startup() {
    const std::string default_line = "SK2 session pins: aspect=original hud_aspect=original two_player_split=vertical\n";
    // A wide fake window with every live option away from the defaults: any live read would show.
    fake.width = 1920; fake.height = 1080;
    fake.graphics.ar_option = AspectRatio::Expand; fake.graphics.hr_option = HUDRatioMode::Full;
    fake.vertical_split = false;
    const float wide = 16.0f / 9.0f;
    const auto pinned_exports = [&](float aspect, float hud, bool vertical, const std::string& where) {
        const unsigned window_reads = fake.window_reads, graphics_reads = fake.graphics_reads, split_reads = fake.split_reads;
        same(export_aspect(original), aspect, where + " aspect");
        same(export_hud_aspect(original), hud, where + " hud aspect");
        require(export_split() == (vertical ? 1 : 0), where + " split direction");
        require(fake.window_reads == window_reads && fake.graphics_reads == graphics_reads && fake.split_reads == split_reads,
                where + ": a pinned export read the window or the live configuration");
    };
    const auto live_exports = [&](const std::string& where) {
        const unsigned window_reads = fake.window_reads, split_reads = fake.split_reads;
        same(export_aspect(original), wide, where + " aspect");
        same(export_hud_aspect(original), wide, where + " hud aspect");
        require(export_split() == 0, where + " split direction");
        require(fake.window_reads > window_reads && fake.split_reads > split_reads, where + ": the live values were not read");
    };

    // Plain play, with and without frame stepping: not a tape run. Nothing is printed, the pins stay as they were, the
    // exports are live.
    pins::set({7, 5, pins::HudAspect::full, true});
    pins::set_active(true);
    for (const bool stepping : {false, true}) {
        const auto plain = stepping ? start_with({{"SK2_FRAME_STEP", "1"}}) : start_with({});
        require(!plain.refused && plain.console.empty() && !pins::active(), "plain play was treated as a tape run");
        require(pins::get().aspect_width == 7, "plain play changed the pins");
        live_exports(stepping ? "plain frame stepping" : "plain play");
    }

    // Recording without frame stepping (the normal-mode recording run): pinned, defaults, exactly one console line.
    const auto record = start_with({{"SK2_INPUT_RECORD", "/tmp/input.tape"}});
    require(!record.refused && pins::active(), "a recording run is not pinned");
    require(record.console == default_line, "recording console line is '" + record.console + "'");
    require(pins::record_line() + "\n" == default_line, "record_line() differs from the printed line");
    pinned_exports(original, original, true, "recording with defaults");
    // Recording with settings, with and without frame stepping.
    for (const bool stepping : {false, true}) {
        const auto set = stepping
            ? start_with({{"SK2_INPUT_RECORD", "t"}, {"SK2_FRAME_STEP", "1"}, {"SK2_SESSION_ASPECT", "16:9"}, {"SK2_SESSION_HUD_ASPECT", "clamp16x9"},
                          {"SK2_SESSION_2P_SPLIT", "horizontal"}})
            : start_with({{"SK2_INPUT_RECORD", "t"}, {"SK2_SESSION_ASPECT", "16:9"}, {"SK2_SESSION_HUD_ASPECT", "clamp16x9"},
                          {"SK2_SESSION_2P_SPLIT", "horizontal"}});
        require(!set.refused && pins::active(), "a recording run with settings was refused");
        require(set.console == "SK2 session pins: aspect=16:9 hud_aspect=clamp16x9 two_player_split=horizontal\n",
                "recording console line with settings is '" + set.console + "'");
        fake.vertical_split = true; // the menu says the opposite of the pin
        pinned_exports(wide, wide, false, "recording with settings");
        fake.vertical_split = false;
    }

    // Replay (with or without frame stepping) and a rollback session: pinned, nothing printed.
    const auto replay = start_with({{"SK2_INPUT_REPLAY", "t"}});
    require(!replay.refused && pins::active() && replay.console.empty(), "a replay without frame stepping is not pinned, or printed");
    require(pins::aspect_text() == "original" && std::string(pins::hud_text()) == "original" && std::string(pins::split_text()) == "vertical",
            "a tape run with nothing set did not install the defaults");
    pinned_exports(original, original, true, "replay with defaults");
    const auto stepped = start_with({{"SK2_INPUT_REPLAY", "t"}, {"SK2_FRAME_STEP", "1"}, {"SK2_SESSION_ASPECT", "16:9"}, {"SK2_SESSION_HUD_ASPECT", "full"}});
    require(!stepped.refused && pins::active() && stepped.console.empty() && pins::aspect_text() == "16:9", "a stepped replay with settings");
    pinned_exports(wide, wide, true, "stepped replay with settings");
    const auto session = start_with({{"SK2_ROLLBACK_SESSION", "1"}, {"SK2_FRAME_STEP", "1"}, {"SK2_SESSION_2P_SPLIT", "horizontal"}});
    require(!session.refused && pins::active() && session.console.empty(), "a rollback session is not pinned, or printed");
    pinned_exports(original, original, false, "session with a split setting");

    // Each setting alone is refused outside a tape run, with or without frame stepping; the refusal names the setting and
    // the modes that allow it, prints nothing and leaves the pins and the mode as they were.
    const struct { const char* name; const char* value; } valid[] = {
        {"SK2_SESSION_ASPECT", "16:9"}, {"SK2_SESSION_HUD_ASPECT", "full"}, {"SK2_SESSION_2P_SPLIT", "horizontal"}};
    for (const auto& setting : valid) for (const bool stepping : {false, true}) {
        const auto alone = stepping ? start_with({{setting.name, setting.value}, {"SK2_FRAME_STEP", "1"}}) : start_with({{setting.name, setting.value}});
        require(alone.refused && contains(alone.error, setting.name) &&
                contains(alone.error, "requires SK2_INPUT_RECORD, SK2_INPUT_REPLAY or SK2_ROLLBACK_SESSION") && alone.console.empty(),
                std::string(setting.name) + " outside a tape run: '" + alone.error + "'");
    }
    require(pins::active() && std::string(pins::split_text()) == "horizontal", "a refused start changed the pins or the mode");
    // A malformed value is refused in every mode, before anything is printed.
    for (const char* mode : {"SK2_INPUT_RECORD", "SK2_INPUT_REPLAY", "SK2_ROLLBACK_SESSION"}) {
        const auto bad_split = start_with({{mode, "1"}, {"SK2_SESSION_2P_SPLIT", "diagonal"}});
        require(bad_split.refused && contains(bad_split.error, "SK2_SESSION_2P_SPLIT must be") && bad_split.console.empty(),
                std::string("a malformed split was accepted with ") + mode);
    }
    const auto bad_plain = start_with({{"SK2_SESSION_ASPECT", "wide"}});
    require(bad_plain.refused && contains(bad_plain.error, "SK2_SESSION_ASPECT must be"), "a malformed aspect was accepted in plain play");
    const auto bad_hud = start_with({{"SK2_INPUT_RECORD", "t"}, {"SK2_SESSION_HUD_ASPECT", "16:9"}});
    require(bad_hud.refused && contains(bad_hud.error, "SK2_SESSION_HUD_ASPECT must be") && bad_hud.console.empty(),
            "a malformed HUD aspect was accepted while recording");
    // An empty mode variable is not a recording or a replay (the input boot ignores it too).
    const auto empty = start_with({{"SK2_INPUT_RECORD", ""}, {"SK2_INPUT_REPLAY", ""}});
    require(!empty.refused && !pins::active() && empty.console.empty(), "empty mode variables started a tape run");
    for (const char* name : mode_names) put_environment(name, nullptr);
}

// The pins a netplay lobby gives a session go by the number of players, and every pane is 16:9: the left and right half of a
// 32:9 frame for two, the quadrants of a 16:9 frame for three and four. The texts parse, and the HUD stays inside 16:9.
void netplay_pins() {
    for (unsigned players = 2; players <= 4; ++players) {
        const pins::Texts texts = pins::netplay(players);
        const pins::Pins parsed = pins::parse(texts.aspect, texts.hud, texts.split);
        require(parsed.hud == pins::HudAspect::clamp16x9 && parsed.vertical_split && parsed.aspect_height != 0,
                "the netplay pins of " + std::to_string(players) + " players are not clamp16x9 / vertical");
        const double frame = static_cast<double>(parsed.aspect_width) / parsed.aspect_height;
        const double pane = players == 2 ? frame / 2.0 : frame; // two panes side by side; a quadrant has the frame's shape
        require(std::abs(pane - 16.0 / 9.0) < 1e-9, "a pane of a netplay session of " + std::to_string(players) + " players is not 16:9");
    }
    require(std::string(pins::netplay(2).aspect) == "32:9" && std::string(pins::netplay(3).aspect) == "16:9" && std::string(pins::netplay(4).aspect) == "16:9",
            "the netplay pins are not 32:9 for two players and 16:9 for three and four");
}
} // namespace

int main() {
    try {
        live_mode();
        pinned_mode();
        settings();
        startup();
        netplay_pins();
        std::cout << "session pin tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "session pin test failed: " << error.what() << '\n';
        return 1;
    }
}
