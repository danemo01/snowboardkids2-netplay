#include "sk2_frame_step.hpp"
#include "ultramodern/frame_step.hpp"
#include "sk2_input.hpp"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/checkpoint.hpp"
#include "sk2_rollback.hpp"
#include "sk2_session_notice.hpp"
#include "sk2_session_pins.hpp"
#include "sk2_audio_reserve.hpp"
#include "sk2_view.hpp"
#include "ultramodern/audio_trace.hpp"
#include "json/json.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>

#ifdef _WIN32
// kernel32, declared by hand so that this file needs no <windows.h>: MOVEFILE_REPLACE_EXISTING (0x1) | MOVEFILE_WRITE_THROUGH (0x8).
extern "C" __declspec(dllimport) int __stdcall MoveFileExW(const wchar_t* existing, const wchar_t* replacement, unsigned long flags);
#endif

namespace sk2::frame_step {
namespace {
std::thread controller;
std::atomic<bool> done{false};
std::atomic<bool> control_failed{false};
std::filesystem::path control_path, status_path, temporary_path;
std::uint64_t sequence = 0;
std::string command_error;
bool accepted = true;
// Control sequence of the last accepted checkpoint/restore command, and the one its result is reported under.
std::uint64_t operation_sequence = 0, operation_seen = 0, operation_result_sequence = 0;
const char* environment(const char* name) {
    const auto* value = std::getenv(name);
    return value && *value ? value : nullptr;
}
nlohmann::json override_status();
nlohmann::json session_status();
// `persistent`: the final status of a run; a replace that keeps failing is retried far longer (Windows only).
void publish(bool persistent = false) {
    const auto state = ultramodern::frame_step::status();
    const char* mode = state.stopped || state.error[0] ? "stopped" : state.booting ? "booting" : state.paused ? "paused" : state.running ? "running" : "stepping";
    nlohmann::json status = {{"format", "sk2-frame-step"}, {"version", 1}, {"policy", "idle-frontier-v1"},
        {"sequence", sequence}, {"accepted", accepted}, {"mode", mode}, {"admitted", state.admitted},
        {"controller_profile", "virtual-four-no-pak-v1"},
        {"completed", state.completed}, {"pending", state.pending}, {"logical_vis", state.logical_vis},
        {"logical_ticks", state.logical_ticks}, {"error", state.error[0] ? std::string(state.error) : state.stopped ? std::string{} : command_error}};
    const auto checkpoint = ultramodern::frame_step::checkpoint_status();
    if (checkpoint.operations != operation_seen) { // each operation (even a refused one) is reported under its own sequence
        operation_seen = checkpoint.operations;
        operation_result_sequence = operation_sequence;
    }
    char hash[24];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(checkpoint.rdram_hash));
    status["checkpoint"] = {{"present", checkpoint.present}, {"completed", checkpoint.completed},
        {"logical_vis", checkpoint.logical_vis}, {"rdram_hash", hash}, {"saves", checkpoint.saves},
        {"restores", checkpoint.restores}, {"last", checkpoint.last}, {"last_sequence", operation_result_sequence},
        {"error", checkpoint.error}, {"diff", checkpoint.diff}, {"lean", ultramodern::checkpoint::lean()}};
    status["input_override"] = override_status();
    // Host settings pinned for the guest in a tape run (recording, replay or session); two peers must agree on all three.
    if (sk2::session_pins::active())
        status["session_pins"] = {{"aspect", sk2::session_pins::aspect_text()}, {"hud_aspect", sk2::session_pins::hud_text()},
                                  {"two_player_split", sk2::session_pins::split_text()}};
    if (sk2::rollback::active()) status["session"] = session_status();
    if (sk2::rollback::active()) {
        // The host audio reserve of a paced session (include/sk2_audio_reserve.hpp). `reserve` is false until the first
        // buffer went through it (and stays false in an unpaced session); levels are what arriving buffers found queued.
        const auto audio = sk2::audio_reserve::snapshot();
        status["session"]["audio"] = {{"reserve", audio.active}, {"target_ms", audio.target_ms}, {"slack_ms", audio.slack_ms},
            {"settings_valid", audio.settings_valid}, {"buffers", audio.buffers}, {"primes", audio.primes},
            {"underruns", audio.underruns}, {"resumes", audio.resumes}, {"drops", audio.drops}, {"silence_ms", audio.silence_ms},
            {"queued_ms", {{"last", audio.queued_last_ms}, {"low", audio.queued_low_ms}, {"max", audio.queued_max_ms},
                           {"mean", audio.queued_mean_ms}}}};
    }
    const auto hidden = ultramodern::frame_step::hidden::counters();
    status["hidden"] = {{"frames", hidden.frames}, {"display_lists_skipped", hidden.display_lists_skipped},
        {"display_lists_rendered_anyway", hidden.display_lists_rendered_anyway},
        {"screen_updates_skipped", hidden.screen_updates_skipped}, {"audio_buffers_muted", hidden.audio_buffers_muted},
        {"pending", hidden.pending}};
    status["renderer"] = {{"render_to_ram", ultramodern::frame_step::hidden::render_to_ram_disabled() ? "disabled" : "default"},
        {"guest_write_calls", hidden.renderer_write_calls}, {"guest_write_bytes", hidden.renderer_write_bytes}};
    // Own view (include/sk2_view.hpp): what this machine shows. Local presentation; absent while the picture is the plain split.
    if (sk2::view::own()) {
        const auto view = sk2::view::report();
        status["view"] = {{"mode", sk2::view::mode_text()}, {"port", view.port >= 0 ? nlohmann::json(view.port) : nlohmann::json()},
            {"port_source", sk2::view::source_text(view.source)}, {"fov", sk2::view::fov_text()},
            {"resolution", sk2::view::resolution_text()},
            {"frames", {{"view", view.view_frames}, {"whole", view.whole_frames}, {"held", view.held_frames}}},
            {"rect", {view.rect[0], view.rect[1], view.rect[2], view.rect[3]}}, {"zoom", view.zoom}, {"scale", view.scale},
            {"skipped_draws", view.skipped_draws}, {"moved_draws", view.moved_draws}};
    }
    {
        std::ofstream file(temporary_path, std::ios::trunc | std::ios::binary);
        file << status.dump() << '\n';
        file.close();
        if (!file) throw std::runtime_error("cannot write frame-step status");
    }
#ifdef _WIN32
    // One atomic replace: MoveFileExW(REPLACE_EXISTING) swaps the directory entry in a single operation, so a reader finds the old
    // status or the new one, never neither (remove + rename left a gap in which the tool read "no status"). It fails while a reader
    // holds the destination open without FILE_SHARE_DELETE (Python's open does): that is retried; a publish that still loses is
    // skipped (the file keeps its previous, complete content and the next publish, 20 ms later, replaces it).
    for (int attempt = 0; attempt < (persistent ? 2000 : 100); ++attempt) {
        if (MoveFileExW(temporary_path.c_str(), status_path.c_str(), 0x1u | 0x8u)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (persistent) std::fprintf(stderr, "SK2 frame-step: the final status could not replace %s\n", status_path.string().c_str());
#else
    (void) persistent;
    std::error_code error;
    std::filesystem::rename(temporary_path, status_path, error);
    if (error) throw std::filesystem::filesystem_error("publish frame-step status", temporary_path, status_path, error);
#endif
}
// ---- speculative input override (Gate H; see sk2_input.hpp and the README) ------------------------------------------
nlohmann::json override_status() {
    nlohmann::json ranges = nlohmann::json::array();
    for (const auto& range : sk2::input::override_list()) {
        nlohmann::json pads = nlohmann::json::array();
        for (const auto& pad : range.pads)
            pads.push_back(pad.set ? nlohmann::json{{"buttons", pad.buttons}, {"x", static_cast<int>(pad.x)},
                                                    {"y", static_cast<int>(pad.y)}} : nlohmann::json(nullptr));
        ranges.push_back({{"first", range.first}, {"count", range.count}, {"pads", pads}});
    }
    return {{"enabled", ultramodern::checkpoint::enabled() && sk2::input::replaying()}, {"ranges", ranges},
            {"applied_frames", sk2::input::override_applied()}};
}
nlohmann::json session_status() {
    const auto s = sk2::rollback::status();
    nlohmann::json depth = nlohmann::json::array();
    for (const auto count : s.depth_hist) depth.push_back(count);
    const auto cost = [](const sk2::rollback::Status::OpCost& c) {
        return nlohmann::json{{"n", c.n}, {"total", static_cast<double>(c.total_ns) / 1e6}, {"max", static_cast<double>(c.max_ns) / 1e6}};
    };
    nlohmann::json result = {{"enabled", s.enabled}, {"state", s.state}, {"source", s.source}, {"delay", s.delay}, {"window", s.window},
        {"period_us", s.period_us}, {"tick", s.tick}, {"head", s.head}, {"committed_through", s.committed_through},
        {"committed_records", s.committed_records}, {"in_flight_predicted", s.in_flight_predicted},
        {"rollbacks", s.rollbacks}, {"pad_mispredictions", s.pad_mispredictions}, {"depth_histogram", depth}, {"resim_frames", s.resim_frames},
        {"hidden_frames", s.hidden_frames}, {"visible_frames", s.visible_frames}, {"checkpoints", s.checkpoints},
        {"checkpoint_refusals", s.checkpoint_refusals}, {"restores", s.restores}, {"restore_refusals", s.restore_refusals},
        {"deep_rollbacks", s.deep_rollbacks}, {"stalled_ticks", s.stalled_ticks}, {"catchup_steps", s.catchup_steps},
        {"deadline_misses", s.deadline_misses}, {"deadline_resets", s.deadline_resets}, {"ring_regrows", s.ring_regrows},
        {"ring_invalidations", s.ring_invalidations}, {"ring_gaps", s.ring_gaps}, {"unsafe_steps", s.unsafe_steps},
        {"uncorrectable", s.uncorrectable}, {"committed_ok", s.committed_ok}, {"last_refusal", s.last_refusal},
        {"error", s.error},
        {"work_ms", {{"median", s.work_median_ms}, {"p95", s.work_p95_ms}, {"max", s.work_max_ms}, {"last", s.work_last_ms}}},
        {"cost_ms", {{"save", cost(s.cost_save)}, {"dry_run", cost(s.cost_dry_run)}, {"restore", cost(s.cost_restore)},
                     {"hidden_frame", cost(s.cost_hidden)}, {"visible_frame", cost(s.cost_visible)}}}};
    result["log_ticks"] = s.log_ticks;
    result["feed"] = s.feed;
    if (!s.prologue.empty()) {
        char digest[24];
        std::snprintf(digest, sizeof digest, "%016llx", static_cast<unsigned long long>(s.prologue_hash));
        result["prologue"] = {{"id", s.prologue}, {"frames", s.prologue_frames}, {"done", s.prologue_done}};
        if (s.prologue_hashed) result["prologue"]["hash"] = digest;
    }
    if (!s.error_kind.empty()) {
        result["error_kind"] = s.error_kind;
        result["error_endpoint"] = s.error_endpoint;
    }
    // What the player is told while the session is not running (include/sk2_session_notice.hpp; the frontend adds the time).
    if (const auto notice = sk2::session_notice::make(s, -1); notice.show)
        result["notice"] = {{"headline", notice.headline}, {"lines", notice.lines}, {"stopped", notice.stopped}};
    if (s.feed == "net") { // the transport, time sync, state hashes and one entry per other endpoint (additive)
        const auto& n = s.net;
        nlohmann::json peers = nlohmann::json::array();
        for (std::size_t endpoint = 0; endpoint < n.peers.size(); ++endpoint) {
            const auto& p = n.peers[endpoint];
            if (!p.exists) continue;
            nlohmann::json entry = {{"endpoint", endpoint}, {"linked", p.linked}, {"ready", p.ready}, {"started", p.started},
                {"silent", p.silent}, {"gone", p.gone}, {"rtt_us", p.rtt_us}, {"rtt_min_us", p.rtt_min_us}, {"local_advantage", p.local_advantage},
                {"remote_advantage", p.remote_advantage}, {"advantage_known", p.advantage_known},
                {"local_advantage_us", p.local_advantage_us}, {"remote_advantage_us", p.remote_advantage_us}, {"datagrams_sent", p.datagrams_sent},
                {"datagrams_received", p.datagrams_received}, {"bytes_sent", p.bytes_sent}, {"bytes_received", p.bytes_received},
                {"send_failures", p.send_failures}, {"frames_new", p.frames_new}, {"frames_duplicate", p.frames_duplicate},
                {"frames_out_of_window", p.frames_out_of_window}, {"repair_blocks", p.repair_blocks}, {"repair_frames", p.repair_frames},
                {"hashes_compared", p.hashes_compared}, {"hash_verified", p.hash_verified}, {"hash_verified_frame", p.hash_verified_frame},
                {"address", p.address}, {"misaddressed", p.misaddressed}, {"route", !p.via_host ? "direct" : n.server.empty() ? "via host" : "via server"}};
            if (p.misaddressed != 0) entry["misaddressed_header"] = {{"from", p.misaddressed_from}, {"to", p.misaddressed_to}};
            if (p.lag_known) { // the tick a remote frame arrived in minus that frame: the last arrival and the latest ever
                entry["lag_last"] = p.lag_last;
                entry["lag_max"] = p.lag_max;
            }
            peers.push_back(entry);
        }
        result["net"] = {{"transport", n.transport}, {"bind", n.bind}, {"self", n.self}, {"endpoints", n.endpoints},
            {"port_owner", n.port_owner}, {"input_delay", n.input_delay}, {"hash_every", n.hash_every},
            {"start_late_us", n.start_late_us}, {"lead", n.lead}, {"stretched_ticks", n.stretched_ticks},
            {"stretch_total_us", n.stretch_total_us}, {"held_ticks", n.held_ticks}, {"hashes_taken", n.hashes_taken},
            {"hashes_submitted", n.hashes_submitted}, {"hashes_skipped", n.hashes_skipped}, {"hash_ms", cost(n.cost_hash)},
            {"malformed", n.malformed}, {"foreign", n.foreign}, {"strangers", n.strangers}, {"stranger", n.stranger}, {"peers", peers}};
        if (n.hash_submitted) result["net"]["hash_submitted_frame"] = n.hash_submitted_frame;
        if (n.impaired) result["net"]["impair"] = {{"sent", n.impair_sent}, {"lost", n.impair_lost}};
        // Relay through the host (endpoint 0): the pairs it carries ("-": none), and what this endpoint's relay link did.
        result["net"]["routes"] = n.routes;
        if (n.relay)
            result["net"]["relay"] = {{"forwarding", n.forwarding}, {"wrapped", n.relay_wrapped}, {"unwrapped", n.relay_unwrapped}, {"forwarded", n.relay_forwarded},
                {"forwarded_bytes", n.relay_forwarded_bytes}, {"refused", n.relay_refused}, {"stray_direct", n.relay_stray}, {"blocked", n.relay_blocked},
                {"queue_dropped", n.relay_queue_dropped}, {"queue_high", n.relay_queue_high}, {"wakeups", n.relay_wakeups}};
        // A relay server carries the relayed pairs instead (the address is this machine's way to it; `closed`: it said the room is gone).
        if (!n.server.empty()) result["net"]["server"] = {{"address", n.server}, {"closed", n.server_closed}};
        if (n.any_build) result["net"]["any_build"] = true; // the executable is not compared (a lobby of different builds, or the override)
    }
    if (s.source == "live") { // who owns which port, and whether its device is there (additive)
        nlohmann::json ports = nlohmann::json::array();
        for (const auto& port : s.ports)
            ports.push_back({{"role", port.role}, {"delay", port.delay}, {"attached", port.attached},
                             {"detached_ticks", port.detached_ticks}, {"device", port.device}});
        result["players"] = s.players;
        result["assign"] = s.assign;
        result["assign_wait"] = s.assign_wait;
        result["ports"] = ports;
        // The device board: who reads the devices, how the last tick found the newest snapshot, and whether anything was ever slow.
        const auto& d = s.devices;
        result["devices"] = {{"reader", d.published ? "main loop" : "tick"}, {"publications", d.publications},
            {"read_max_ms", static_cast<double>(d.read_max_us) / 1000.0}, {"slow_reads", d.slow_reads},
            {"gap_max_ms", static_cast<double>(d.gap_max_us) / 1000.0}, {"found", d.found},
            {"age_ms", static_cast<double>(d.age_us) / 1000.0}, {"age_max_ms", static_cast<double>(d.age_max_us) / 1000.0},
            {"repeated_ticks", d.repeated_ticks}, {"stale_ticks", d.stale_ticks}, {"unpublished_ticks", d.unpublished_ticks},
            {"busy_reads", d.busy_reads}, {"captured", d.captured},
            {"sample_max_ms", static_cast<double>(d.sample_max_us) / 1000.0}, {"slow_samples", d.slow_samples},
            {"added", d.added}, {"removed", d.removed}};
    }
    return result;
}
void reject(const std::string& text) { accepted = false; command_error = text; }
bool integer_in(const nlohmann::json& value, long long low, long long high, long long& result) {
    if (!value.is_number_integer()) return false;
    result = value.get<long long>();
    return result >= low && result <= high;
}
void input_override(const nlohmann::json& command) {
    if (!ultramodern::checkpoint::enabled() || !sk2::input::replaying())
        return reject("input_override requires SK2_CHECKPOINT=1 and SK2_INPUT_REPLAY");
    if (!ultramodern::frame_step::status().paused) return reject("input_override requires paused mode");
    sk2::input::Override request;
    for (const auto& item : command.items()) {
        const auto& key = item.key();
        if (key != "sequence" && key != "command" && key != "first" && key != "count" && key != "neutral" && key != "pads")
            return reject("invalid input_override command: unknown key " + key);
    }
    if (!command.contains("first") || !command["first"].is_number_unsigned() || !command.contains("count") ||
        !command["count"].is_number_unsigned())
        return reject("invalid input_override command: first and count must be unsigned integers");
    request.first = command["first"].get<std::uint64_t>();
    request.count = command["count"].get<std::uint64_t>();
    const bool neutral = command.contains("neutral"), pads = command.contains("pads");
    if (neutral == pads) return reject("invalid input_override command: exactly one of neutral and pads");
    if (neutral) {
        if (!command["neutral"].is_boolean() || !command["neutral"].get<bool>())
            return reject("invalid input_override command: neutral must be true");
        for (auto& pad : request.pads) pad = {true, 0, 0, 0};
    } else {
        const auto& list = command["pads"];
        if (!list.is_array() || list.size() != 4) return reject("invalid input_override command: pads needs exactly four entries");
        for (std::size_t index = 0; index < 4; ++index) {
            const auto& entry = list[index];
            if (entry.is_null()) continue;
            long long buttons = 0, x = 0, y = 0;
            if (!entry.is_object() || entry.size() != 3 || !entry.contains("buttons") || !entry.contains("x") ||
                !entry.contains("y") || !integer_in(entry["buttons"], 0, 65535, buttons) ||
                !integer_in(entry["x"], -128, 127, x) || !integer_in(entry["y"], -128, 127, y))
                return reject("invalid input_override command: a pad is null or {buttons u16, x i8, y i8}");
            request.pads[index] = {true, static_cast<std::uint16_t>(buttons), static_cast<std::int8_t>(x),
                                   static_cast<std::int8_t>(y)};
        }
    }
    switch (sk2::input::override_set(request)) {
    case sk2::input::OverrideResult::ok: break;
    case sk2::input::OverrideResult::not_replay: reject("input_override requires SK2_CHECKPOINT=1 and SK2_INPUT_REPLAY"); break;
    case sk2::input::OverrideResult::invalid: reject("invalid input_override command: empty range or no pad"); break;
    case sk2::input::OverrideResult::past: reject("input_override frame range lies in applied history (first < cursor)"); break;
    case sk2::input::OverrideResult::beyond_tape: reject("input_override frame range extends past the end of the tape"); break;
    case sk2::input::OverrideResult::overlap: reject("input_override overlaps an active override (clear first)"); break;
    case sk2::input::OverrideResult::full: reject("input_override has too many ranges (16)"); break;
    }
}
#ifndef _WIN32
// SIGTERM and SIGINT. SDL installs handlers that turn them into a quit request, which a started game answers with the "Are you sure you want to quit?"
// prompt: an unattended process never leaves, and a plain kill loses the committed tape. Once the game runs, these replace them: the signal only sets
// a flag (async-signal-safe) and the controller thread, which owns the control file anyway, quits the way the control file's quit does.
volatile std::sig_atomic_t terminate_signal = 0;
extern "C" void on_terminate_signal(int) { terminate_signal = 1; }
void poll_terminate_signal() {
    static bool installed = false;
    if (!installed && ultramodern::is_game_started()) { // SDL has installed its own by now
        struct sigaction action {};
        action.sa_handler = on_terminate_signal;
        sigemptyset(&action.sa_mask);
        sigaction(SIGTERM, &action, nullptr);
        sigaction(SIGINT, &action, nullptr);
        installed = true;
    }
    if (terminate_signal) {
        terminate_signal = 0;
        ultramodern::quit();
    }
}
#else
void poll_terminate_signal() {}
#endif
void consume() {
    std::ifstream file(control_path, std::ios::binary);
    if (!file) return;
    std::array<char, 4097> bytes{};
    file.read(bytes.data(), bytes.size());
    const auto count = file.gcount();
    if (count == static_cast<std::streamsize>(bytes.size())) {
        accepted = false; command_error = "command exceeds 4096 bytes"; return;
    }
    const auto command = nlohmann::json::parse(bytes.begin(), bytes.begin() + count, nullptr, false);
    if (command.is_discarded() || !command.is_object() || !command.contains("sequence") ||
        !command["sequence"].is_number_unsigned() || command["sequence"].get<std::uint64_t>() == 0) {
        accepted = false; command_error = "command requires positive unsigned sequence"; return;
    }
    const auto incoming = command["sequence"].get<std::uint64_t>();
    if (incoming <= sequence) return;
    sequence = incoming;
    accepted = true; command_error.clear();
    if (!command.contains("command") || !command["command"].is_string()) {
        accepted = false; command_error = "missing command"; return;
    }
    const auto action = command["command"].get<std::string>();
    if (action == "quit") { ultramodern::quit(); return; } // the normal shutdown, from any state, also during a session
    if (sk2::rollback::active()) { // the rollback session owns the frame schedule: only pause/continue make sense
        if (action == "pause") { sk2::rollback::request_pause(); return; }
        if (action == "continue") { sk2::rollback::request_resume(); return; }
        if (action == "step" || action == "checkpoint" || action == "restore" || action == "input_override" ||
            action == "input_clear") {
            reject("rollback session active: " + action + " is not available");
            return;
        }
    }
    if (action == "pause") ultramodern::frame_step::request_pause();
    else if (action == "continue") ultramodern::frame_step::request_continue();
    else if (action == "step") {
        std::uint64_t hidden = 0;
        if (command.contains("hidden")) {
            if (!command["hidden"].is_number_unsigned()) {
                accepted = false; command_error = "step hidden must be an unsigned integer"; return;
            }
            hidden = command["hidden"].get<std::uint64_t>();
        }
        if (!command.contains("count") || !command["count"].is_number_unsigned()) {
            accepted = false; command_error = "step requires paused mode and count in 1..1000000";
        } else if (hidden > command["count"].get<std::uint64_t>()) {
            accepted = false; command_error = "step hidden must not exceed count";
        } else if (!ultramodern::frame_step::request_steps(command["count"].get<std::uint64_t>(), hidden)) {
            accepted = false; command_error = "step requires paused mode and count in 1..1000000";
        }
    } else if (action == "checkpoint" || action == "restore") {
        const bool restore = action == "restore";
        bool verify_only = false;
        if (command.contains("verify_only")) {
            if (!restore || !command["verify_only"].is_boolean()) {
                accepted = false; command_error = "verify_only is a boolean option of restore";
                return;
            }
            verify_only = command["verify_only"].get<bool>();
        }
        if (!ultramodern::checkpoint::enabled()) {
            accepted = false; command_error = action + " requires SK2_CHECKPOINT=1";
        } else if (!(restore ? ultramodern::frame_step::request_restore(verify_only) : ultramodern::frame_step::request_checkpoint())) {
            accepted = false;
            command_error = ultramodern::frame_step::status().paused ? "another checkpoint operation is pending" : action + " requires paused mode";
        } else {
            operation_sequence = sequence;
        }
    } else if (action == "input_override") {
        input_override(command);
    } else if (action == "input_clear") {
        if (!ultramodern::checkpoint::enabled() || !sk2::input::replaying())
            reject("input_clear requires SK2_CHECKPOINT=1 and SK2_INPUT_REPLAY");
        else if (!ultramodern::frame_step::status().paused) reject("input_clear requires paused mode");
        else sk2::input::override_clear();
    } else if (action != "status") {
        accepted = false; command_error = "unknown command";
    }
}

// Opt-in parked-site audit (SK2_SITE_AUDIT_LOG): one JSON line per distinct paused frontier, written on the idle
// guest at the settle point. Diagnostic evidence only; nothing here feeds back into scheduling or guest state.
constexpr std::uint32_t main_tick_vram = 0x8009ADE0; // original main simulation tick (u16), as sk2_input_prepare reads it
struct SiteAudit {
    std::FILE* file = nullptr;
    std::uint32_t tick_vram = 0;
    std::uint64_t settles = 0, records = 0;
    std::array<std::uint64_t, 3> last{};
    std::uint64_t markers = 0;
    long version_offset = 0; // position of the header's single version digit
} audit;
bool write_line(const nlohmann::json& record) noexcept {
    try {
        const auto text = record.dump() + '\n';
        return std::fwrite(text.data(), 1, text.size(), audit.file) == text.size() && std::fflush(audit.file) == 0;
    } catch (const std::exception&) { return false; }
}
const char* kind_name(ultramodern::frame_step::ParkKind kind) noexcept {
    using Kind = ultramodern::frame_step::ParkKind;
    switch (kind) {
    case Kind::recv: return "recv";
    case Kind::send: return "send";
    case Kind::jam: return "jam";
    case Kind::admission: return "admission_waiter";
    case Kind::running: return "running";
    default: return "unknown";
    }
}
// A stamped site is its call-site vram; an unstamped park is still named by what is observable.
std::string site_id(const ultramodern::frame_step::ParkedGuest& guest) {
    using Kind = ultramodern::frame_step::ParkKind;
    char text[48];
    if (guest.kind == Kind::running) return "running";
    if (guest.site) std::snprintf(text, sizeof text, "%08X", guest.site);
    else if (guest.kind == Kind::recv || guest.kind == Kind::send || guest.kind == Kind::jam)
        std::snprintf(text, sizeof text, "?%s:%08X", kind_name(guest.kind), static_cast<std::uint32_t>(guest.queue));
    else std::snprintf(text, sizeof text, "?%s", kind_name(guest.kind));
    return text;
}
std::uint16_t guest_halfword(RDRAM_ARG std::uint32_t vram) noexcept {
    const auto word = *TO_PTR(std::uint32_t, static_cast<std::int32_t>(vram & ~3u));
    return static_cast<std::uint16_t>((vram & 2) ? word : word >> 16);
}
void observe_settle(RDRAM_ARG const ultramodern::frame_step::SettleSample& sample) {
    using ultramodern::frame_step::ParkCheck;
    using ultramodern::frame_step::ParkKind;
    ++audit.settles;
    const std::array<std::uint64_t, 3> frontier{sample.admitted, sample.completed, sample.logical_vis};
    // A redundant re-settle of the same frontier (e.g. `pause` while paused) ran no guest: not a new sample.
    if (audit.records && frontier == audit.last) return;
    nlohmann::json threads = nlohmann::json::array();
    for (std::size_t index = 0; index < sample.count; ++index) {
        const auto& guest = sample.guests[index];
        const bool queued = guest.kind == ParkKind::recv || guest.kind == ParkKind::send || guest.kind == ParkKind::jam;
        const auto queue = static_cast<std::uint32_t>(guest.queue);
        threads.push_back({{"id", guest.id}, {"os_thread", static_cast<std::uint32_t>(guest.thread)},
            {"kind", kind_name(guest.kind)},
            {"queue", queued ? nlohmann::json(queue) : nlohmann::json(nullptr)},
            {"args", queued ? nlohmann::json::array({queue, guest.arg5, guest.arg6}) : nlohmann::json(nullptr)},
            {"site", guest.site ? nlohmann::json(guest.site) : nlohmann::json(nullptr)},
            {"site_id", site_id(guest)}, {"deep", guest.deep},
            {"verified", guest.check == ParkCheck::none ? nlohmann::json(nullptr) :
                nlohmann::json(guest.check == ParkCheck::confirmed)}});
    }
    const nlohmann::json record = {{"type", "settle"}, {"seq", audit.records}, {"admitted", sample.admitted},
        {"completed", sample.completed}, {"logical_vis", sample.logical_vis}, {"logical_ticks", sample.logical_ticks},
        {"main_tick", guest_halfword(PASS_RDRAM audit.tick_vram)},
        {"run_queue_empty", sample.run_queue_empty}, {"ingress_empty", sample.ingress_empty},
        {"polling_zero", sample.polling_zero}, {"tasks_pending_zero", sample.tasks_pending_zero},
        {"threads", threads}};
    if (!write_line(record)) ultramodern::frame_step::fail("site audit log write failed");
    audit.last = frontier;
    ++audit.records;
}
// After the runtime has joined every guest: nothing can still be writing a record.
void finish_site_audit() noexcept {
    if (!audit.file) return;
    ultramodern::frame_step::set_settle_observer(nullptr);
    const std::string error = ultramodern::frame_step::status().error;
    bool ok = write_line({{"type", "end"}, {"settles", audit.settles}, {"records", audit.records}, {"error", error}});
    if (audit.markers && ok) { // A log containing markers is version 2: the digit has the same width, patched in place.
        ok = std::fflush(audit.file) == 0 && std::fseek(audit.file, audit.version_offset, SEEK_SET) == 0 &&
             std::fputc('2', audit.file) != EOF;
    }
    ok = std::fclose(audit.file) == 0 && ok;
    audit.file = nullptr;
    if (!ok) std::fprintf(stderr, "SK2 site audit: could not finish the log; it is incomplete\n");
}
}
void start_site_audit(const std::filesystem::path& path, std::uint32_t tick_vram) {
    if (audit.file) throw std::runtime_error("site audit already started");
    if (!ultramodern::frame_step::enabled()) throw std::runtime_error("site audit requires frame stepping");
    if (tick_vram & 1) throw std::runtime_error("site audit tick address must be halfword aligned");
#ifdef _WIN32
    audit.file = _wfopen(path.c_str(), L"wbx");
#else
    audit.file = std::fopen(path.c_str(), "wbx");
#endif
    if (!audit.file)
        throw std::runtime_error("site audit exclusive creation failed: " + path.string() + ": " + std::strerror(errno));
    audit.tick_vram = tick_vram;
    audit.settles = audit.records = 0;
    audit.last = {};
    if (!write_line({{"type", "header"}, {"format", "sk2-site-audit"}, {"version", 1}, {"policy", "idle-frontier-v1"},
                     {"tick_vram", tick_vram}})) {
        std::fclose(audit.file);
        audit.file = nullptr;
        throw std::runtime_error("cannot write site audit header");
    }
    audit.version_offset = std::ftell(audit.file) - 3; // keys are sorted: the header ends with "version":1}\n
    audit.markers = 0;
    ultramodern::frame_step::set_settle_observer(observe_settle);
}
void write_site_audit_marker(const char* event, std::uint64_t completed, std::uint64_t logical_vis) {
    if (!audit.file) return;
    if (!write_line({{"type", "marker"}, {"event", event}, {"completed", completed}, {"logical_vis", logical_vis}}))
        ultramodern::frame_step::fail("site audit log write failed");
    ++audit.markers;
}
void start() {
    const auto* enabled = environment("SK2_FRAME_STEP");
    const auto* control = environment("SK2_FRAME_STEP_CONTROL");
    const auto* status = environment("SK2_FRAME_STEP_STATUS");
    const auto* site_audit = environment("SK2_SITE_AUDIT_LOG");
    if (!enabled && !control && !status) {
        if (site_audit) throw std::runtime_error("SK2_SITE_AUDIT_LOG requires SK2_FRAME_STEP=1");
        if (environment("SK2_AUDIO_TRACE")) throw std::runtime_error("SK2_AUDIO_TRACE requires SK2_FRAME_STEP=1");
        sk2::session_pins::start(); // a recording or replay without frame stepping is pinned too
        return;
    }
    if (!enabled || std::string(enabled) != "1" || !control || !status)
        throw std::runtime_error("frame stepping requires SK2_FRAME_STEP=1, SK2_FRAME_STEP_CONTROL and SK2_FRAME_STEP_STATUS");
    control_path = std::filesystem::absolute(std::filesystem::path(reinterpret_cast<const char8_t*>(control))).lexically_normal();
    status_path = std::filesystem::absolute(std::filesystem::path(reinterpret_cast<const char8_t*>(status))).lexically_normal();
    temporary_path = status_path; temporary_path += ".tmp";
    if (control_path == status_path || control_path == temporary_path || std::filesystem::exists(status_path) ||
        std::filesystem::exists(temporary_path))
        throw std::runtime_error("frame-step status and .tmp must be fresh paths distinct from control");
    std::filesystem::path audit_path;
    if (site_audit) {
        audit_path = std::filesystem::absolute(std::filesystem::path(reinterpret_cast<const char8_t*>(site_audit))).lexically_normal();
        if (audit_path == control_path || audit_path == status_path || audit_path == temporary_path ||
            std::filesystem::exists(audit_path))
            throw std::runtime_error("site audit log must be a fresh path distinct from the frame-step files");
    }
    ultramodern::frame_step::enable(environment("SK2_INPUT_REPLAY") != nullptr || environment("SK2_ROLLBACK_SESSION") != nullptr);
    sk2::session_pins::start(); // refuses malformed SK2_SESSION_* values, and any of them outside a tape run
    // The renderer never writes guest RAM in frame-step mode, so RDRAM does not depend on the host GPU or on which frames
    // were hidden. SK2_RT64_RENDER_TO_RAM=1 restores RT64's default (experiments only: hidden frames then always draw).
    if (const auto* render_to_ram = environment("SK2_RT64_RENDER_TO_RAM")) {
        const std::string value = render_to_ram;
        if (value != "0" && value != "1") throw std::runtime_error("SK2_RT64_RENDER_TO_RAM must be 0 or 1");
        ultramodern::frame_step::hidden::configure(value == "0");
    } else {
        ultramodern::frame_step::hidden::configure(true);
    }
    // SK2_AUDIO_TRACE=<fresh path>: one line per guest audio buffer, heard or muted (ultramodern/audio_trace.hpp); a session's
    // trace and the trace of a straight replay of its committed tape are compared by scripts/compare-audio-trace.py.
    if (const auto* audio_trace = environment("SK2_AUDIO_TRACE")) {
        const auto path = std::filesystem::absolute(std::filesystem::path(reinterpret_cast<const char8_t*>(audio_trace))).lexically_normal();
        std::string error;
        if (path == control_path || path == status_path || path == temporary_path) error = "the path must differ from the frame-step files";
        if (!error.empty() || !ultramodern::audio_trace::open(path, error)) throw std::runtime_error("SK2_AUDIO_TRACE: " + error);
    }
    if (site_audit) start_site_audit(audit_path, main_tick_vram);
    publish();
    controller = std::thread([] {
        try {
            while (!done.load(std::memory_order_acquire)) {
                poll_terminate_signal(); consume(); publish();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            publish(true);
        } catch (const std::exception& error) {
            control_failed.store(true, std::memory_order_release);
            std::fprintf(stderr, "SK2 frame-step control failed: %s\n", error.what());
            try { ultramodern::frame_step::fail("frame-step control/status I/O failure"); }
            catch (const ultramodern::frame_step::Failure&) {}
            try { publish(); } catch (const std::exception&) {}
        }
    });
}
void stop() noexcept {
    sk2::rollback::finalize(); // guests are joined: commit the unconfirmed truths before the committed tape is finalised
    ultramodern::checkpoint::close_trace(); // guests are joined by now
    ultramodern::frame_step::timing::close();
    finish_site_audit();
    if (!controller.joinable()) return;
    ultramodern::frame_step::stop();
    done.store(true, std::memory_order_release);
    controller.join();
    if (control_failed.load(std::memory_order_acquire)) {
        // The controller may have exited on I/O failure before stopped was
        // published. This is the UI thread, after join, never a guest producer.
        try { publish(true); }
        catch (const std::exception& error) { std::fprintf(stderr, "SK2 final frame-step status failed: %s\n", error.what()); }
    }
}
}
