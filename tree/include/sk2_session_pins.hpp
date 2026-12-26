#pragma once

// Session-pinned presentation settings.
//
// Three host settings reach guest memory through patch code: the target aspect ratio and the HUD aspect ratio
// (recomp_get_target_aspect_ratio / recomp_get_target_hud_aspect_ratio: HUD positions, scissors, culling and projection
// tags are computed from them in guest code) and the two-player split direction (latched into a guest global at race
// start). Live, they come from the window size and the configuration menu. Whenever the run belongs to an input tape
// (one is being recorded: SK2_INPUT_RECORD; or the inputs are replayed or served: SK2_INPUT_REPLAY, a rollback session;
// with or without frame stepping) the guest state must be a function of the tape alone, on every machine and for the
// later replay, so in those runs the exports in src/game/recomp_api.cpp return the values pinned here instead. A recorded
// run therefore never depends on the window's size, which no tape stores. In plain play nothing here is consulted.
//
//   SK2_SESSION_ASPECT      original (default) | W:H      W, H in 1..65535, e.g. 16:9
//   SK2_SESSION_HUD_ASPECT  original (default) | clamp16x9 | full
//   SK2_SESSION_2P_SPLIT    vertical (default) | horizontal
//
// `original` is the ratio the guest passes in (4/3 at every call site), which is also what a 4:3 window returns with
// either aspect option; W:H is evaluated exactly like a W x H window with the Expand option. The HUD setting is the HUD
// ratio mode applied to that aspect, as in the live path. Read once at startup (start()), before the guest runs, then
// immutable. Header-only so that every binary that links src/game/frame_step.cpp gets it without a source-list change.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <utility>

namespace sk2::session_pins {
enum class HudAspect { original, clamp16x9, full };
struct Pins {
    unsigned aspect_width = 0, aspect_height = 0; // 0:0 = original
    HudAspect hud = HudAspect::original;
    bool vertical_split = true;
};

namespace detail {
inline Pins pins;
inline bool active = false;
inline bool parse_dimension(const std::string& text, unsigned& value) {
    if (text.empty() || text.size() > 5 || text[0] == '0') return false;
    value = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') return false;
        value = value * 10 + static_cast<unsigned>(digit - '0');
    }
    return value <= 65535;
}
} // namespace detail

inline const Pins& get() noexcept { return detail::pins; }
// Tests, and the netplay lobby (the pins of a session it starts come with the start message). Not for use while guests run.
inline void set(const Pins& pins) noexcept { detail::pins = pins; }

// True when the exports must answer from the pins: decided once by start() from the run's input mode.
inline bool active() noexcept { return detail::active; }
// Tests only.
inline void set_active(bool active) noexcept { detail::active = active; }

inline float target_aspect(float original) noexcept {
    const Pins& pins = detail::pins;
    if (pins.aspect_height == 0) return original;
    // The live expression for the Expand option, with the pinned size in place of the window size.
    return std::max(static_cast<float>(pins.aspect_width) / static_cast<float>(pins.aspect_height), original);
}
inline float target_hud_aspect(float original) noexcept {
    switch (detail::pins.hud) {
        case HudAspect::clamp16x9: return std::min(target_aspect(original), 16.0f / 9.0f);
        case HudAspect::full: return target_aspect(original);
        case HudAspect::original:
        default: return original;
    }
}
inline bool vertical_split() noexcept { return detail::pins.vertical_split; }

// The setting strings, for the status file and for comparing two peers.
inline std::string aspect_text() {
    const Pins& pins = detail::pins;
    return pins.aspect_height == 0 ? "original" : std::to_string(pins.aspect_width) + ":" + std::to_string(pins.aspect_height);
}
inline const char* hud_text() noexcept {
    switch (detail::pins.hud) {
        case HudAspect::clamp16x9: return "clamp16x9";
        case HudAspect::full: return "full";
        case HudAspect::original:
        default: return "original";
    }
}
inline const char* split_text() noexcept { return detail::pins.vertical_split ? "vertical" : "horizontal"; }

// A null argument is the default. Throws std::runtime_error naming the setting on any other spelling.
inline Pins parse(const char* aspect, const char* hud, const char* split) {
    Pins pins;
    if (aspect != nullptr) {
        const std::string text = aspect;
        if (text != "original") {
            const auto colon = text.find(':');
            if (colon == std::string::npos || !detail::parse_dimension(text.substr(0, colon), pins.aspect_width) ||
                !detail::parse_dimension(text.substr(colon + 1), pins.aspect_height))
                throw std::runtime_error("SK2_SESSION_ASPECT must be original or W:H with W and H in 1..65535");
        }
    }
    if (hud != nullptr) {
        const std::string text = hud;
        if (text == "original") pins.hud = HudAspect::original;
        else if (text == "clamp16x9") pins.hud = HudAspect::clamp16x9;
        else if (text == "full") pins.hud = HudAspect::full;
        else throw std::runtime_error("SK2_SESSION_HUD_ASPECT must be original, clamp16x9 or full");
    }
    if (split != nullptr) {
        const std::string text = split;
        if (text == "vertical") pins.vertical_split = true;
        else if (text == "horizontal") pins.vertical_split = false;
        else throw std::runtime_error("SK2_SESSION_2P_SPLIT must be vertical or horizontal");
    }
    return pins;
}

// The pins of a netplay session, by the number of players (README "Net session"): every pane is 16:9, so that a machine in own
// view (sk2_view.hpp) shows its player's pane as a full 16:9 picture. Two players share the frame left and right (32:9 in all),
// three and four have quadrants of a 16:9 frame; the HUD and the menus stay inside 16:9. Identity: every machine uses the same.
struct Texts { const char* aspect; const char* hud; const char* split; };
constexpr Texts netplay(unsigned players) noexcept {
    return players == 2 ? Texts{"32:9", "clamp16x9", "vertical"} : Texts{"16:9", "clamp16x9", "vertical"};
}

// The line a recording run prints at startup, so that its console log states what a replay of the tape must be given.
inline std::string record_line() {
    return "SK2 session pins: aspect=" + aspect_text() + " hud_aspect=" + hud_text() + " two_player_split=" + split_text();
}

// Startup, before the runtime starts. The pins are active when the environment asks for an input tape session: a recording
// (SK2_INPUT_RECORD), a replay (SK2_INPUT_REPLAY) or a rollback session (SK2_ROLLBACK_SESSION), the same test the guest's
// input boot applies. A SK2_SESSION_* setting given without one of them is refused, like every other SK2_* setting whose
// mode is off; a malformed value is refused in either case. A recording run prints record_line() once to `console`.
inline void start(std::FILE* console = stdout) {
    const auto environment = [](const char* name) -> const char* {
        const char* value = std::getenv(name);
        return value != nullptr && value[0] != '\0' ? value : nullptr;
    };
    const char* const aspect = environment("SK2_SESSION_ASPECT");
    const char* const hud = environment("SK2_SESSION_HUD_ASPECT");
    const char* const split = environment("SK2_SESSION_2P_SPLIT");
    const Pins pins = parse(aspect, hud, split);
    const bool recording = environment("SK2_INPUT_RECORD") != nullptr;
    const bool tape_session = recording || environment("SK2_INPUT_REPLAY") != nullptr || std::getenv("SK2_ROLLBACK_SESSION") != nullptr;
    if (!tape_session) {
        for (const auto& [name, value] : {std::pair{"SK2_SESSION_ASPECT", aspect}, std::pair{"SK2_SESSION_HUD_ASPECT", hud},
                                          std::pair{"SK2_SESSION_2P_SPLIT", split}})
            if (value != nullptr)
                throw std::runtime_error(std::string(name) + " requires SK2_INPUT_RECORD, SK2_INPUT_REPLAY or SK2_ROLLBACK_SESSION");
        detail::active = false;
        return;
    }
    detail::pins = pins;
    detail::active = true;
    if (recording && console != nullptr) {
        std::fprintf(console, "%s\n", record_line().c_str());
        std::fflush(console);
    }
}
} // namespace sk2::session_pins
