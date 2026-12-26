// Audio of a rollback session (audio stage A1 and A2) on the session fixtures of tests/frame_step.cpp.
//
// The fixtures are compiled into this program as they are: the checkpointable guest, the tape tools, the reference child
// and the session child with its scripted delays, refusals and catch-up. Three names are redirected while that file is
// read: its main() (this program has its own), the VI handler that every fixture run installs,
//     step::set_callbacks(fixture_vi, step::advance_timers)  ->  step::set_callbacks(::au_vi, step::advance_timers)
// and the audio device it installs,
//     set_audio_callbacks(audio)                             ->  set_audio_callbacks(::au_device(audio))
// so that the guest gets an audio source and the host a recording device without a change in that file. The source does
// what the game does: at every VI tick of a frame's window it queues two buffers (ultramodern::queue_audio_buffer), whose
// samples are a function of the guest state before that frame.
//
// T1a (--audio-script child): the split itself. A scripted hook grants frames with every combination of "hide the video"
//      and "mute the audio": what reaches the device follows the audio flag alone; a `step N` batch still hides and
//      mutes together.
// T1b (session children): every frame's audio reaches the device once, at its first simulation, in order; re-simulated
//      frames are muted; hidden catch-up frames are heard. Needs the session's call site (the small patch to
//      src/game/rollback_session.cpp); without it the test asserts the previous rule (hidden = muted) instead.
// T2:  the same session with a silent device and with a device that sleeps and reports a random queue length: every
//      frontier (RDRAM hash, guest outputs, every domain digest including the audio accounting), every counter and every
//      delivery is identical, and the guest never asks the device for its queue length.
// T3:  the audio trace (ultramodern/audio_trace.hpp) of each session against the trace of the straight replay, compared
//      by scripts/compare-audio-trace.py: the buffers a session committed for every frame are the replay's, byte for
//      byte; a changed hash in the committed pass is found; the trace does not depend on the device either.
// Host wiring (--audio-status child; only with the status patch to src/game/frame_step.cpp): through the product path
//      sk2::frame_step::start(), SK2_AUDIO_TRACE opens the trace (and refuses an existing file), and the status file
//      carries the reserve counters of include/sk2_audio_reserve.hpp under session.audio.
#include "sk2_frame_step.hpp"
#include "sk2_input.hpp"
#include "sk2_tape_domain.hpp"
#include "sk2_rollback.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/scheduler_observer.hpp"
#include "ultramodern/checkpoint.hpp"
#include "ultramodern/audio_trace.hpp"
#include "json/json.hpp"
#ifdef SK2_AU_HOST_WIRING
#include "sk2_audio_reserve.hpp"
#endif

void au_vi();
ultramodern::audio_callbacks_t au_device(const ultramodern::audio_callbacks_t& stock);

// The project headers above are read before the redirection, so that their own declarations stay untouched.
#define main sk2_frame_step_fixture_main
#define SK2_AU_SELECT(first, second, name, ...) name
#define SK2_AU_VI(vi, timers) set_callbacks(::au_vi, timers)
#define SK2_AU_PLAIN(callbacks) set_callbacks(callbacks)
#define set_callbacks(...) SK2_AU_SELECT(__VA_ARGS__, SK2_AU_VI, SK2_AU_PLAIN, )(__VA_ARGS__)
#define set_audio_callbacks(callbacks) set_audio_callbacks(::au_device(callbacks))
#include "../frame_step.cpp"
#undef set_audio_callbacks
#undef set_callbacks
#undef main

#if !defined(SK2_AU_TAPE_TOOL) || !defined(SK2_AU_COMPARE_TOOL)
#error "SK2_AU_TAPE_TOOL and SK2_AU_COMPARE_TOOL (script paths) are defined by tests/hardening/audio_session.cmake"
#endif

namespace {
void require(bool condition, const std::string& message) { require(condition, message.c_str()); }
// ---- the audio source and the recording device --------------------------------------------------------------------------
constexpr s32 au_buffers[2] = {static_cast<s32>(0x8000A000u), static_cast<s32>(0x8000A800u)};
constexpr std::uint32_t au_bytes[2] = {1472, 1408}; // 368 and 352 stereo frames, the game's two buffer sizes
struct AuTick { std::uint64_t completed = 0; bool hidden = false, muted = false; };
struct AuDelivery { std::uint64_t completed = 0, samples = 0, hash = 0; };
bool au_source = false, au_slow = false;
bool au_reserve = false;                 // the device applies the host reserve policy, as src/main/main.cpp does
std::uint64_t au_reserve_queued = 0;     // output frames in a device queue that never drains (the fixture is unpaced)
std::vector<AuTick> au_ticks;            // every VI tick that queued audio, in order (idle guest)
std::vector<AuDelivery> au_deliveries;   // every buffer the device was given, in order (idle guest)
std::atomic<std::uint64_t> au_feedback_calls{0};
std::uint64_t au_noise = 0x2545F4914F6CDD1Dull;
std::uint64_t au_next_noise() {
    au_noise ^= au_noise << 13; au_noise ^= au_noise >> 7; au_noise ^= au_noise << 17;
    return au_noise;
}
std::uint64_t au_fnv(const void* data, std::size_t size, std::uint64_t hash = 1469598103934665603ull) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t index = 0; index < size; ++index) hash = (hash ^ bytes[index]) * 1099511628211ull;
    return hash;
}
void au_queue_samples(int16_t* data, size_t samples) {
    if (au_slow) std::this_thread::sleep_for(std::chrono::microseconds(200 + au_next_noise() % 2800));
    au_deliveries.push_back({step::counters_get().completed, samples, au_fnv(data, samples * sizeof(int16_t))});
#ifdef SK2_AU_HOST_WIRING
    if (au_reserve) {
        const auto decision = sk2::audio_reserve::on_buffer(au_reserve_queued, 48000);
        au_reserve_queued += decision.silence_frames;
        if (!decision.drop()) au_reserve_queued += samples / 2 * 48000 / 22050;
    }
#endif
}
// In frame-step mode the guest's queue length is virtual: nothing may ever ask the device.
size_t au_frames_remaining() {
    au_feedback_calls.fetch_add(1);
    return static_cast<size_t>(au_next_noise() % 100000);
}
void au_install(bool slow) {
    au_source = true;
    au_slow = slow;
    set_audio_frequency(22050); // the game's rate: two buffers per frame then outgrow what a VI drains, as in the game
}
void au_write(const std::filesystem::path& file) {
    std::ofstream out(file, std::ios::trunc);
    for (const auto& tick : au_ticks) out << "TICK " << tick.completed << ' ' << tick.hidden << ' ' << tick.muted << '\n';
    for (const auto& delivery : au_deliveries) out << "SINK " << delivery.completed << ' ' << delivery.samples << ' ' << delivery.hash << '\n';
    const auto hidden = step::hidden::counters();
    out << "HID " << hidden.frames << ' ' << hidden.audio_buffers_muted << '\n';
    out << "CALLS " << au_feedback_calls.load() << '\n';
    require(static_cast<bool>(out), "cannot write the audio result file");
}
} // namespace

// The audio device of every fixture run in this program: the stock one, or the recording device once a source is on.
ultramodern::audio_callbacks_t au_device(const ultramodern::audio_callbacks_t& stock) {
    if (!au_source) return stock;
    ultramodern::audio_callbacks_t device{};
    device.queue_samples = au_queue_samples;
    device.get_frames_remaining = au_frames_remaining;
    return device;
}

// The VI handler of every fixture run in this program: the stock handler, then the frame's two audio buffers.
void au_vi() {
    fixture_vi();
    if (!au_source) return;
    std::uint8_t* const rdram = memory; // TO_PTR
    const std::uint64_t completed = step::counters_get().completed;
    au_ticks.push_back({completed, step::hidden::active(), step::hidden::muted()});
    // The samples depend on the guest state before this frame (the guest outputs fold every input so far), not on host state.
    std::uint64_t seed = au_fnv(TO_PTR(std::uint8_t, ck_out), 28);
    for (unsigned index = 0; index < 2; ++index) {
        auto* samples = TO_PTR(int16_t, au_buffers[index]);
        for (std::uint32_t at = 0; at < au_bytes[index] / sizeof(int16_t); ++at) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull + index;
            samples[at] = static_cast<int16_t>(seed >> 40);
        }
        queue_audio_buffer(rdram, au_buffers[index], au_bytes[index]);
    }
}

namespace {
// ---- children -----------------------------------------------------------------------------------------------------------
// The stock reference/session child with an audio source and a device: audio=silent|slow, audio_out=<file>, trace=<file>.
void au_rollback_child() {
    const std::string audio = rb_arg("audio");
    if (!audio.empty()) au_install(audio == "slow");
    if (!rb_arg("trace").empty()) {
        std::string error;
        require(ultramodern::audio_trace::open(rb_arg("trace"), error), error);
    }
    rollback_child();
    ultramodern::audio_trace::close();
    if (!rb_arg("audio_out").empty()) au_write(rb_arg("audio_out"));
}

// T1a: frames granted one by one from the session hook, each with its own pair of flags.
struct AuStep { bool hide = false, mute = false, legacy = false; };
std::vector<AuStep> au_script;
std::size_t au_script_at = 0;
std::atomic<bool> au_script_go{false}, au_script_done{false}, au_script_refused{false};
step::session::Result au_script_hook(std::uint8_t*) {
    if (!au_script_go.load() || au_script_done.load()) return {};
    if (au_script_at == au_script.size()) { au_script_done.store(true); return {}; }
    const AuStep next = au_script[au_script_at++];
    if (!(next.legacy ? step::session::step(next.hide) : step::session::step(next.hide, next.mute))) {
        au_script_refused.store(true);
        au_script_done.store(true);
        return {};
    }
    return {step::session::Action::proceed, 0};
}
void au_script_child(const std::filesystem::path& trace) {
    for (unsigned index = 0; index < 16; ++index) au_script.push_back({index % 2 != 0, (index / 2) % 2 != 0, false});
    for (unsigned index = 0; index < 8; ++index) au_script.push_back({index % 3 == 0, false, true}); // the one-flag call
    au_install(false);
    // The trace: a fresh file only, one at a time.
    std::string error;
    require(!trace.empty(), "--audio-script needs the path of the trace to write");
    { std::ofstream existing(trace); }
    require(!ultramodern::audio_trace::open(trace, error) && error.find("exists already") != std::string::npos && !ultramodern::audio_trace::enabled(),
            "an existing file was taken for the audio trace");
    std::filesystem::remove(trace);
    error.clear();
    require(ultramodern::audio_trace::open(trace, error) && ultramodern::audio_trace::enabled(), error);
    require(!ultramodern::audio_trace::open(trace.string() + ".second", error) && error.find("already open") != std::string::npos, "a second audio trace was opened");
    ck_input_mode = false;
    step::session::set_hook(au_script_hook);
    CkRun run;
    try {
        require(step::hidden::counters().audio_buffers_muted == 0 && !step::hidden::muted(), "muted before the first frame");
        au_script_go.store(true);
        step::wake();
        until([] { return au_script_done.load() && step::status().paused; }, "the scripted frames did not finish");
        require(!au_script_refused.load() && !guest_failed.load(), "a scripted step was refused");
        const std::uint64_t scripted = au_script.size();
        require(step::status().completed == scripted && !step::hidden::muted() && !step::hidden::active(), "the script did not end at a plain frontier");
        // The control path: a batch hides and mutes the same frames.
        require(step::request_steps(4, 2), "the batch was refused");
        until([&] { const auto state = step::status(); return state.paused && state.completed == scripted + 4; }, "the batch did not settle");
        // A restore (counters_set back to an earlier frontier) clears both modes, whatever batch was running: without the
        // reset the two frames after the restored frontier would still count as hidden and muted.
        const auto before_batch = step::counters_get();
        require(step::request_steps(2, 2), "the second batch was refused");
        until([&] { const auto state = step::status(); return state.paused && state.completed == scripted + 6; }, "the second batch did not settle");
        step::counters_set(before_batch);
        require(!step::hidden::muted() && !step::hidden::active() && step::hidden::counters().pending == 0, "a restored branch must be shown and heard");
        run.finish();
        require(!guest_failed.load() && !step::status().error[0], "the scripted run failed");
    } catch (...) { run.abort(); throw; }
    run.cleanup();
    ultramodern::audio_trace::close();
    require(!ultramodern::audio_trace::enabled(), "the audio trace is still enabled after close");

    // Frame i is simulated from frontier i; the first frame has no VI tick (the guest starts at its admission point).
    std::vector<AuTick> ticks;
    std::vector<std::uint64_t> heard;
    std::uint64_t hidden_frames = 0, muted_buffers = 0;
    for (std::uint64_t frame = 0; frame < au_script.size() + 6; ++frame) {
        AuStep flags;
        if (frame < au_script.size()) flags = au_script[frame];
        else flags.hide = flags.mute = frame < au_script.size() + 2 || frame >= au_script.size() + 4; // the two batches
        if (frame < au_script.size() && flags.legacy) flags.mute = flags.hide;
        if (flags.hide) ++hidden_frames;
        if (frame == 0) continue;
        ticks.push_back({frame, flags.hide, flags.mute});
        if (flags.mute) muted_buffers += 2;
        else { heard.push_back(frame); heard.push_back(frame); }
    }
    require(au_ticks.size() == ticks.size(), "the audio source ran " + std::to_string(au_ticks.size()) + " times for " + std::to_string(ticks.size()) + " frames");
    for (std::size_t index = 0; index < ticks.size(); ++index)
        require(au_ticks[index].completed == ticks[index].completed && au_ticks[index].hidden == ticks[index].hidden && au_ticks[index].muted == ticks[index].muted,
                "frame " + std::to_string(ticks[index].completed) + " was not simulated with the flags it was granted with");
    require(au_deliveries.size() == heard.size(), "the device got " + std::to_string(au_deliveries.size()) + " buffers, expected " + std::to_string(heard.size()));
    for (std::size_t index = 0; index < heard.size(); ++index)
        require(au_deliveries[index].completed == heard[index] && au_deliveries[index].samples == au_bytes[index % 2] / 2,
                "delivery " + std::to_string(index) + " is not the buffer of frame " + std::to_string(heard[index]));
    const auto counters = step::hidden::counters();
    require(counters.frames == hidden_frames && counters.audio_buffers_muted == muted_buffers,
            "hidden frames " + std::to_string(counters.frames) + "/" + std::to_string(hidden_frames) + ", muted buffers " +
            std::to_string(counters.audio_buffers_muted) + "/" + std::to_string(muted_buffers));
    require(au_feedback_calls.load() == 0, "the guest asked the device for its queue length");
}

#ifdef SK2_AU_HOST_WIRING
std::string au_read(const std::filesystem::path& file); // with the parent side, below
// The product path: frame stepping started by sk2::frame_step::start() from the environment, a session, the status file.
void au_status_child(const std::filesystem::path& trace, bool existing) {
    rb_script = SK2_AU_TAPE_TOOL;
    RbSetup setup;
    const std::vector<sk2::input::Frame> frames = rb_load(setup.tape("multi"));
    environment("SK2_ROLLBACK_SESSION", "1");
    environment("SK2_AUDIO_TRACE", trace.string());
    au_install(false);
    au_reserve = true;
    ck_input_mode = true;
    if (existing) { // a trace never overwrites a file: the run is refused before it starts
        { std::ofstream file(trace); }
        try {
            CkRun refused(5000, false, true);
            refused.abort(); // reached only when the file was accepted: stop the runtime before reporting it
        } catch (const std::runtime_error& error) {
            require(std::string(error.what()).find("SK2_AUDIO_TRACE: the audio trace file exists already") != std::string::npos, error.what());
            return;
        }
        throw std::runtime_error("SK2_AUDIO_TRACE accepted an existing file");
    }
    sk2::rollback::Settings settings;
    settings.delay = {0, 3, 1, 8};
    settings.window = 8;
    settings.period_us = 0;
    settings.predict_from = 0;
    settings.tape_out = setup.root / "committed.tape";
    sk2::rollback::install(settings, std::make_unique<sk2::rollback::ScriptedSource>(frames), nullptr);
    CkRun run(5000, false, true);
    nlohmann::json status;
    try {
        std::string error;
        require(sk2::rollback::begin_installed(rb_identity(), 0, error), error.c_str());
        step::wake();
        until_for(60000ms, [] { return exited.load() || sk2::rollback::status().state == "done"; }, "the session did not complete");
        require(!guest_failed.load(), "a fixture guest failed");
        run.finish(); // the final status is published here
        status = nlohmann::json::parse(au_read(run.status));
    } catch (...) { run.abort(); throw; }
    sk2::input::stop();
    require(status.at("session").at("state") == "done", "the final status does not show the finished session");
    const auto& audio = status.at("session").at("audio");
    const auto counted = sk2::audio_reserve::snapshot();
    require(audio.size() == 11 && audio.at("queued_ms").size() == 4, "session.audio has other fields than documented: " + audio.dump());
    require(audio.at("reserve") == true && audio.at("target_ms") == 60 && audio.at("slack_ms") == 100 && audio.at("settings_valid") == true,
            "session.audio settings: " + audio.dump());
    require(counted.buffers == au_deliveries.size() && audio.at("buffers") == counted.buffers && audio.at("primes") == 1 && audio.at("underruns") == 0 &&
            audio.at("resumes") == 0 && audio.at("drops") == counted.drops && counted.drops > 0 && audio.at("silence_ms") == 60,
            "session.audio counters: " + audio.dump());
    // The fixture's queue never drains: it fills to target + slack and stays there, one buffer above at most.
    require(audio.at("queued_ms").at("last") == counted.queued_last_ms && audio.at("queued_ms").at("max") == counted.queued_max_ms &&
            audio.at("queued_ms").at("low") == 60 && counted.queued_max_ms > 160 && counted.queued_max_ms <= 177 &&
            audio.at("queued_ms").at("mean").get<double>() > 100.0, "session.audio levels: " + audio.dump());
    std::size_t lines = 0;
    for (const char character : au_read(trace)) lines += character == '\n';
    require(!au_ticks.empty() && lines == 1 + 2 * au_ticks.size(), "SK2_AUDIO_TRACE did not write one line per queued buffer");
    run.cleanup();
}
#endif

// ---- the parent side ------------------------------------------------------------------------------------------------------
struct AuResult {
    std::vector<AuTick> ticks;
    std::vector<AuDelivery> deliveries;
    std::uint64_t hidden_frames = 0, muted_buffers = 0, feedback_calls = 0;
};
AuResult au_parse(const std::filesystem::path& file) {
    AuResult result;
    std::ifstream in(file);
    require(static_cast<bool>(in), "a child wrote no audio result file");
    std::string kind;
    bool complete = false;
    while (in >> kind) {
        if (kind == "TICK") { AuTick tick; in >> tick.completed >> tick.hidden >> tick.muted; result.ticks.push_back(tick); }
        else if (kind == "SINK") { AuDelivery delivery; in >> delivery.completed >> delivery.samples >> delivery.hash; result.deliveries.push_back(delivery); }
        else if (kind == "HID") in >> result.hidden_frames >> result.muted_buffers;
        else if (kind == "CALLS") { in >> result.feedback_calls; complete = true; }
        else throw std::runtime_error("malformed audio result file");
        require(static_cast<bool>(in), "malformed audio result line");
    }
    require(complete, "an audio result file is incomplete");
    return result;
}
struct AuRun { RbResult result; AuResult audio; std::filesystem::path trace; };
AuRun au_run(RbSetup& setup, const std::string& pattern, const std::string& options, const char* device) {
    const auto serial = std::to_string(setup.serial + 1);
    const auto file = setup.root / ("audio-" + serial + ".txt");
    AuRun run;
    run.trace = setup.root / ("audio-trace-" + serial + ".jsonl");
    run.result = setup.run(pattern, options + " audio=" + device + " audio_out=" + file.string() + " trace=" + run.trace.string());
    run.audio = au_parse(file);
    return run;
}
std::string au_read(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    require(static_cast<bool>(in), "cannot read " + file.string());
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}
// scripts/compare-audio-trace.py with `arguments`; the exit status and everything it printed.
RbExec au_compare(const std::string& arguments, const std::filesystem::path& log) {
    const std::string command = std::string("python3 \"") + SK2_AU_COMPARE_TOOL + "\" " + arguments + " >\"" + log.string() + "\" 2>&1";
    const int raw = std::system(command.c_str());
    RbExec result;
#ifdef _WIN32
    result.code = raw;
#else
    result.code = WIFEXITED(raw) ? WEXITSTATUS(raw) : -1;
#endif
    result.output = au_read(log);
    return result;
}
std::string au_quoted(const std::filesystem::path& path) { return "\"" + path.string() + "\""; }

// What the device must have been given, from the frames the source saw. Returns {re-simulated, hidden catch-up} frames.
std::pair<std::uint64_t, std::uint64_t> au_check_deliveries(const AuResult& audio, const std::string& label) {
    std::vector<std::uint64_t> heard;
    std::uint64_t reached = 0, next_forward = 1, again = 0, catchup = 0;
    for (const auto& tick : audio.ticks) {
        const std::string frame = "frame " + std::to_string(tick.completed);
        if (tick.completed <= reached) { // simulated before: a re-simulation after a restore
            ++again;
            require(tick.hidden, label + ": re-simulated " + frame + " was shown");
            require(tick.muted, label + ": re-simulated " + frame + " was not muted: its audio would be heard twice");
            continue;
        }
        require(tick.completed == next_forward, label + ": " + frame + " was simulated for the first time out of order");
        ++next_forward;
        reached = tick.completed;
#ifdef SK2_AU_SESSION_MAPPING
        require(!tick.muted, label + ": " + frame + " was simulated for the first time but muted" +
                             (tick.hidden ? " (a hidden catch-up frame: its audio would never be heard)" : ""));
#else
        require(tick.muted == tick.hidden, label + ": " + frame + " does not follow the one-flag rule (hidden = muted)");
#endif
        if (tick.hidden) ++catchup;
        if (!tick.muted) { heard.push_back(tick.completed); heard.push_back(tick.completed); }
    }
    require(next_forward == rb_frames, label + ": the frames simulated for the first time end at " + std::to_string(next_forward - 1));
    require(audio.deliveries.size() == heard.size(), label + ": the device got " + std::to_string(audio.deliveries.size()) + " buffers, expected " + std::to_string(heard.size()));
    for (std::size_t index = 0; index < heard.size(); ++index)
        require(audio.deliveries[index].completed == heard[index] && audio.deliveries[index].samples == au_bytes[index % 2] / 2,
                label + ": delivery " + std::to_string(index) + " is not the buffer of frame " + std::to_string(heard[index]));
    std::uint64_t muted = 0;
    for (const auto& tick : audio.ticks) if (tick.muted) muted += 2;
    require(audio.muted_buffers == muted, label + ": " + std::to_string(audio.muted_buffers) + " muted buffers counted, " + std::to_string(muted) + " expected");
    require(audio.feedback_calls == 0, label + ": the guest asked the device for its queue length");
    return {again, catchup};
}
bool au_same(const AuResult& a, const AuResult& b) {
    if (a.ticks.size() != b.ticks.size() || a.deliveries.size() != b.deliveries.size() || a.hidden_frames != b.hidden_frames ||
        a.muted_buffers != b.muted_buffers) return false;
    for (std::size_t index = 0; index < a.ticks.size(); ++index)
        if (a.ticks[index].completed != b.ticks[index].completed || a.ticks[index].hidden != b.ticks[index].hidden || a.ticks[index].muted != b.ticks[index].muted) return false;
    for (std::size_t index = 0; index < a.deliveries.size(); ++index)
        if (a.deliveries[index].completed != b.deliveries[index].completed || a.deliveries[index].samples != b.deliveries[index].samples ||
            a.deliveries[index].hash != b.deliveries[index].hash) return false;
    return true;
}

void au_case() {
    rb_script = SK2_AU_TAPE_TOOL;
    RbSetup setup;
    {   // T1a, and the trace of a run without any restore
        const auto trace = setup.root / "script-trace.jsonl";
        const auto executed = rb_exec("--audio-script " + au_quoted(trace), setup.root / "script.log");
        require(executed.code == 0, ("the scripted mute/hide run failed:\n" + executed.output).c_str());
        const auto checked = au_compare("--check " + au_quoted(trace), setup.root / "script-check.log");
        require(checked.code == 0 && checked.output.find("OK: 29 frames, 58 buffers (30 muted), 83520 bytes, 0 restores") != std::string::npos,
                "the trace of the scripted run: " + checked.output);
    }
    // The straight replay: every frame from the second on is shown and heard, two buffers each.
    const AuRun reference = au_run(setup, "multi", "scenario=ref", "silent");
    {
        require(reference.audio.ticks.size() == rb_frames - 1 && reference.audio.hidden_frames == 0 && reference.audio.muted_buffers == 0,
                "the straight replay hid or muted a frame");
        const auto counts = au_check_deliveries(reference.audio, "straight replay");
        require(counts.first == 0 && counts.second == 0, "the straight replay re-simulated or hid a frame");
        const AuRun slow = au_run(setup, "multi", "scenario=ref", "slow"); // T2 on a plain replay
        require(rb_first_difference(reference.result, slow.result) < 0 && au_same(reference.audio, slow.audio),
                "a straight replay depends on the audio device");
        require(reference.audio.deliveries.size() > 2 && reference.audio.deliveries[0].hash != reference.audio.deliveries[2].hash,
                "the audio source does not follow the guest state");
        require(au_read(reference.trace) == au_read(slow.trace), "the audio trace of a straight replay depends on the audio device");
        std::size_t lines = 0;
        for (const char character : au_read(reference.trace)) lines += character == '\n';
        require(lines == 1 + 2 * reference.audio.ticks.size(), "the audio trace does not hold one line per queued buffer");
        // Every line of the replay's trace describes the buffer the device was given at that point: frame, size, hash.
        std::istringstream trace_lines(au_read(reference.trace));
        std::string line;
        std::getline(trace_lines, line);
        require(nlohmann::json::parse(line) == nlohmann::json({{"format", "sk2-audio-trace"}, {"version", 1}}), "the audio trace header is wrong: " + line);
        for (const auto& delivery : reference.audio.deliveries) {
            require(static_cast<bool>(std::getline(trace_lines, line)), "the audio trace is shorter than what the device got");
            const auto entry = nlohmann::json::parse(line);
            char hash[17];
            std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(delivery.hash));
            require(entry.size() == 8 && entry.at("pass") == 0 && entry.at("from") == 0 && entry.at("completed") == delivery.completed &&
                    entry.at("vis") == delivery.completed && entry.at("rate") == 22050 && entry.at("bytes") == delivery.samples * 2 &&
                    entry.at("fnv") == hash && entry.at("muted") == false, "an audio trace line does not describe the buffer the device got: " + line);
        }
    }
    const std::string frames = std::to_string(rb_frames - 1), buffers = std::to_string(2 * (rb_frames - 1)),
                      bytes = std::to_string((rb_frames - 1) * (au_bytes[0] + au_bytes[1]));
    bool tampered = false;
    struct Scenario { const char* name; const char* options; bool catchup; };
    const Scenario scenarios[] = {
        {"delays 0,3,1,8 with a delay-only start", "d=0,3,1,8 w=8 p=12 catchup=2", true},
        {"delay 3 with a refused save", "d=3 w=8 p=0 inject=f2", true},
        {"delay 2, no catch-up allowed", "d=2 w=8 p=0 catchup=0", false},
    };
    for (const Scenario& scenario : scenarios) {
        const std::string label = scenario.name;
        const AuRun silent = au_run(setup, "multi", scenario.options, "silent");
        require(silent.result.text.at("state") == "done" && silent.result.at("committed_ok") == 1, label + ": the session did not finish");
        // The committed branch equals the straight replay at every frontier, audio accounting and audio memory included.
        const auto difference = rb_first_difference(reference.result, silent.result);
        require(difference < 0, label + ": the session differs from the straight replay at frontier " + std::to_string(difference));
        // T1b
        const auto counts = au_check_deliveries(silent.audio, label);
        require(counts.first > 0 && silent.result.at("rollbacks") > 0, label + ": nothing was re-simulated");
        require(counts.first <= silent.result.at("resim_frames") && silent.audio.hidden_frames == silent.result.at("hidden_frames"),
                label + ": the hidden-frame counters disagree with the session");
        if (scenario.catchup) require(counts.second > 0 && silent.result.at("catchup_steps") > 0, label + ": no catch-up frame ran");
        else require(counts.second == 0, label + ": a catch-up frame ran");
        // T2
        const AuRun slow = au_run(setup, "multi", scenario.options, "slow");
        const auto device = rb_first_difference(silent.result, slow.result);
        require(device < 0, label + ": frontier " + std::to_string(device) + " depends on the audio device");
        for (const char* name : {"tick", "head", "rollbacks", "resim_frames", "hidden_frames", "visible_frames", "checkpoints", "restores",
                                 "stalled_ticks", "catchup_steps", "committed_records", "unsafe_steps"})
            require(silent.result.at(name) == slow.result.at(name), label + ": session counter " + name + " depends on the audio device");
        require(au_same(silent.audio, slow.audio), label + ": what the device was given depends on how fast it takes it");
        require(slow.audio.feedback_calls == 0, label + ": the guest asked the slow device for its queue length");
        require(au_read(silent.trace) == au_read(slow.trace), label + ": the audio trace depends on the audio device");
        // T3
        const std::string pair = au_quoted(reference.trace) + " " + au_quoted(silent.trace) + " --require-restore --require-common " + frames;
        const auto log = setup.root / ("compare-" + std::to_string(setup.serial) + ".log");
#ifdef SK2_AU_SESSION_MAPPING
        const auto compared = au_compare(pair, log);
#else
        const auto compared = au_compare(pair + " --no-mute-check", log);
        if (scenario.catchup) { // the one-flag rule mutes the catch-up frames, which nobody has heard: the comparator says so
            const auto strict = au_compare(pair, log);
            require(strict.code == 1 && strict.output.find("is simulated for the first time but its audio was muted") != std::string::npos,
                    label + ": the muted catch-up frames were not reported: " + strict.output);
        }
#endif
        require(compared.code == 0 && compared.output.find("MATCH (committed audio == reference): " + frames + " frames, " + buffers + " buffers, " + bytes + " bytes; " +
                    std::to_string(silent.result.at("restores")) + " restores") != std::string::npos,
                label + ": the committed audio differs from the straight replay: " + compared.output);
        if (!tampered) { // one changed hash in the committed pass is a difference
            tampered = true;
            std::string text = au_read(silent.trace);
            const auto at = text.rfind("\"fnv\":\"");
            require(at != std::string::npos, "no hash in the session's audio trace");
            text[at + 7] = text[at + 7] == '0' ? '1' : '0';
            const auto changed = setup.root / "tampered-trace.jsonl";
            { std::ofstream out(changed, std::ios::binary); out << text; }
            const auto found = au_compare(au_quoted(reference.trace) + " " + au_quoted(changed) + " --no-mute-check", log);
            require(found.code == 1 && found.output.find("DIFFERENCE: frame " + frames + " buffer 1 field=fnv") != std::string::npos,
                    label + ": a changed committed hash was not found: " + found.output);
        }
    }
#ifdef SK2_AU_HOST_WIRING
    {
        const auto trace = setup.root / "status-trace.jsonl";
        auto executed = rb_exec("--audio-status " + au_quoted(trace), setup.root / "status.log");
        require(executed.code == 0, "the status run failed:\n" + executed.output);
        const auto checked = au_compare("--check " + au_quoted(trace), setup.root / "status-check.log");
        require(checked.code == 0 && checked.output.find("OK: " + frames + " frames") != std::string::npos, "the trace of the status run: " + checked.output);
        executed = rb_exec("--audio-status " + au_quoted(setup.root / "status-trace-existing.jsonl") + " existing", setup.root / "status-existing.log");
        require(executed.code == 0, "the refusal run failed:\n" + executed.output);
    }
#else
    std::cout << "audio session: the status patch is not applied; SK2_AUDIO_TRACE and session.audio were not checked\n";
#endif
#ifndef SK2_AU_SESSION_MAPPING
    std::cout << "audio session: the session call site is not patched; the one-flag rule (hidden = muted) was checked instead of T1b\n";
#endif
}
} // namespace

int main(int argc, char** argv) {
    try {
        rb_self = argv[0];
        const std::string mode = argc > 1 ? argv[1] : "";
        if (mode == "--rollback-child") {
            for (int index = 2; index < argc; ++index) {
                const std::string argument = argv[index];
                const auto equals = argument.find('=');
                require(equals != std::string::npos, "a rollback child argument needs key=value");
                rb_kv[argument.substr(0, equals)] = argument.substr(equals + 1);
            }
            au_rollback_child();
        } else if (mode == "--audio-script") {
            au_script_child(argc > 2 ? argv[2] : "");
#ifdef SK2_AU_HOST_WIRING
        } else if (mode == "--audio-status") {
            au_status_child(argc > 2 ? argv[2] : "", argc > 3);
#endif
        } else if (mode.empty()) {
            au_case();
            std::cout << "audio session tests passed\n";
        } else {
            throw std::runtime_error("unknown mode " + mode);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "audio session test: " << error.what() << '\n';
        return 1;
    }
}
