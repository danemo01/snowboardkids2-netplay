#pragma once

// Own view: in a multiplayer race, show only one player's pane of the split screen, full-window.
//
// A LOCAL presentation setting of this machine. It is not part of a session's identity and peers need not agree on it:
// the game still simulates and draws the same N-pane frame on every machine (the display list in guest memory is the
// same), and only the host renderer shows a rectangle of the finished frame (lib/rt64/src/common/rt64_own_view.h).
// Nothing derived from it, in particular not the local port, is ever written to guest memory or returned to guest code.
//
//   SK2_VIEW             split (default) | own
//   SK2_VIEW_PORT        auto (default) | 0 | 1 | 2 | 3     the port (player - 1) whose pane is shown
//   SK2_VIEW_FOV         auto (default) | guest
//   SK2_VIEW_RESOLUTION  auto (default) | plain
//
// `own` needs a run that belongs to an input tape (SK2_INPUT_RECORD, SK2_INPUT_REPLAY or SK2_ROLLBACK_SESSION), because
// only there is the picture's layout pinned (sk2_session_pins.hpp): the renderer then draws the frame with the pinned
// aspect ratio whatever the window's shape is, and shows the pane (a race frame that has one for the port; what the game
// draws over the whole screen there, the pause menu and the progress strip, is moved into the pane) or the frame's centre
// in the window's shape (any other frame: menus, loading, results). `auto` takes the port from the session: the one port this machine plays (a net session:
// the port this endpoint owns; a loopback session: the one port without delay); with none or several the picture stays
// split. A replay has no local port, so it needs a number. `SK2_VIEW_FOV=auto` narrows the pane's camera to the
// single-player one where the game uses a wider one (the left/right two-player split), `guest` shows it as the game
// draws it. `SK2_VIEW_RESOLUTION=auto` renders the frame with more rows while a pane with fewer rows than the frame is
// shown (top/bottom halves and quadrants: twice), `plain` keeps the configured resolution (the pane is then upscaled).
// The other three settings are refused without SK2_VIEW=own, and SK2_VIEW=own outside a tape run, like every SK2_*
// setting whose mode is off. Read once at startup. Header-only (see sk2_session_pins.hpp for why).

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <utility>

namespace sk2::view {
enum class Mode { split, own };
enum class PortSource { none, setting, session };
struct Settings {
    Mode mode = Mode::split;
    int port = -1;              // -1: auto
    bool reference_fov = true;  // SK2_VIEW_FOV=auto
    bool supersample = true;    // SK2_VIEW_RESOLUTION=auto
};

// The projection matrix group ids the race patches give a player's views (patches/transform_ids.h:
// PROJECTION_RACE_PLAYER_TRANSFORM_ID_START and PROJECTION_RACE_PLAYER_PARENT_TRANSFORM_ID_START, plus the port; emitted by
// patches/render_frame_projection_tagging.c tagPerspectiveProjection for the camera and the root viewport of each pane).
constexpr std::uint32_t race_player_projection_id = 0x00001000;
constexpr std::uint32_t race_player_parent_projection_id = 0x00001005;
// The single-player race camera (lib/sk2-decomp/src/race/race_session.c:719-731): 70 degrees vertically at 4:3.
constexpr float reference_tan_half_fov_y = 0.70020754f; // tan(35 degrees)
constexpr float reference_aspect = 4.0f / 3.0f;

// What the renderer reports back, copied here by the host glue for the status file. Never read by the simulation.
struct Report {
    int port = -1;
    PortSource source = PortSource::none;
    std::uint64_t view_frames = 0, whole_frames = 0, held_frames = 0;
    float rect[4] = {};
    float zoom = 1.0f;
    unsigned scale = 1;
    unsigned skipped_draws = 0, moved_draws = 0;
};

namespace detail {
inline Settings settings;
inline std::atomic<int> port{-1};
inline std::atomic<int> source{0};
inline std::atomic<std::uint64_t> view_frames{0}, whole_frames{0}, held_frames{0};
inline std::atomic<float> rect[4] = {};
inline std::atomic<float> zoom{1.0f};
inline std::atomic<unsigned> scale{1};
inline std::atomic<unsigned> skipped_draws{0}, moved_draws{0};
} // namespace detail

inline const Settings& get() noexcept { return detail::settings; }
// Tests, and the netplay lobby when it starts a session (a local choice of its screen; the main thread, before the game starts).
inline void set(const Settings& settings) noexcept { detail::settings = settings; }
inline bool own() noexcept { return detail::settings.mode == Mode::own; }

inline const char* mode_text() noexcept { return own() ? "own" : "split"; }
inline const char* fov_text() noexcept { return detail::settings.reference_fov ? "auto" : "guest"; }
inline const char* resolution_text() noexcept { return detail::settings.supersample ? "auto" : "plain"; }
inline const char* source_text(PortSource source) noexcept {
    switch (source) {
        case PortSource::setting: return "setting";
        case PortSource::session: return "session";
        case PortSource::none:
        default: return "none";
    }
}

// A null argument is the default. Throws std::runtime_error naming the setting on any other spelling.
inline Settings parse(const char* view, const char* port, const char* fov, const char* resolution) {
    Settings settings;
    if (view != nullptr) {
        const std::string text = view;
        if (text == "own") settings.mode = Mode::own;
        else if (text != "split") throw std::runtime_error("SK2_VIEW must be split or own");
    }
    if (port != nullptr) {
        const std::string text = port;
        if (text.size() == 1 && text[0] >= '0' && text[0] <= '3') settings.port = text[0] - '0';
        else if (text != "auto") throw std::runtime_error("SK2_VIEW_PORT must be auto, 0, 1, 2 or 3");
    }
    if (fov != nullptr) {
        const std::string text = fov;
        if (text == "guest") settings.reference_fov = false;
        else if (text != "auto") throw std::runtime_error("SK2_VIEW_FOV must be auto or guest");
    }
    if (resolution != nullptr) {
        const std::string text = resolution;
        if (text == "plain") settings.supersample = false;
        else if (text != "auto") throw std::runtime_error("SK2_VIEW_RESOLUTION must be auto or plain");
    }
    return settings;
}

// Startup, after sk2::frame_step::start() (which starts the session pins) and before the runtime starts.
inline void start() {
    const auto environment = [](const char* name) -> const char* {
        const char* value = std::getenv(name);
        return value != nullptr && value[0] != '\0' ? value : nullptr;
    };
    const char* const view = environment("SK2_VIEW");
    const char* const port = environment("SK2_VIEW_PORT");
    const char* const fov = environment("SK2_VIEW_FOV");
    const char* const resolution = environment("SK2_VIEW_RESOLUTION");
    const Settings settings = parse(view, port, fov, resolution);
    if (settings.mode != Mode::own) {
        for (const auto& [name, value] : {std::pair{"SK2_VIEW_PORT", port}, std::pair{"SK2_VIEW_FOV", fov},
                                          std::pair{"SK2_VIEW_RESOLUTION", resolution}})
            if (value != nullptr) throw std::runtime_error(std::string(name) + " requires SK2_VIEW=own");
    } else if (environment("SK2_INPUT_RECORD") == nullptr && environment("SK2_INPUT_REPLAY") == nullptr &&
               std::getenv("SK2_ROLLBACK_SESSION") == nullptr) {
        throw std::runtime_error("SK2_VIEW=own requires SK2_INPUT_RECORD, SK2_INPUT_REPLAY or SK2_ROLLBACK_SESSION");
    }
    detail::settings = settings;
}

// Host glue only (the main thread): what is shown, for the status file.
inline void report(const Report& report) noexcept {
    detail::port.store(report.port, std::memory_order_relaxed);
    detail::source.store(static_cast<int>(report.source), std::memory_order_relaxed);
    detail::view_frames.store(report.view_frames, std::memory_order_relaxed);
    detail::whole_frames.store(report.whole_frames, std::memory_order_relaxed);
    detail::held_frames.store(report.held_frames, std::memory_order_relaxed);
    for (int index = 0; index < 4; index++) detail::rect[index].store(report.rect[index], std::memory_order_relaxed);
    detail::zoom.store(report.zoom, std::memory_order_relaxed);
    detail::scale.store(report.scale, std::memory_order_relaxed);
    detail::skipped_draws.store(report.skipped_draws, std::memory_order_relaxed);
    detail::moved_draws.store(report.moved_draws, std::memory_order_relaxed);
}
inline Report report() noexcept {
    Report report;
    report.port = detail::port.load(std::memory_order_relaxed);
    report.source = static_cast<PortSource>(detail::source.load(std::memory_order_relaxed));
    report.view_frames = detail::view_frames.load(std::memory_order_relaxed);
    report.whole_frames = detail::whole_frames.load(std::memory_order_relaxed);
    report.held_frames = detail::held_frames.load(std::memory_order_relaxed);
    for (int index = 0; index < 4; index++) report.rect[index] = detail::rect[index].load(std::memory_order_relaxed);
    report.zoom = detail::zoom.load(std::memory_order_relaxed);
    report.scale = detail::scale.load(std::memory_order_relaxed);
    report.skipped_draws = detail::skipped_draws.load(std::memory_order_relaxed);
    report.moved_draws = detail::moved_draws.load(std::memory_order_relaxed);
    return report;
}
} // namespace sk2::view
