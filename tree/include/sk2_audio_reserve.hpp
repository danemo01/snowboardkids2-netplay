#pragma once

// Host-side audio reserve of a paced rollback session (audio stage A4).
//
// Why. In frame-step mode the guest's view of the audio queue is virtual (ultramodern/src/audio.cpp: logical_bytes), so
// the game always "sees" its usual reserve while the real device queue hovers near empty: every tick that is a few
// milliseconds late is heard as a gap. The reserve lives on the host side instead, after the logical accounting, where
// nothing it does can reach guest state:
//   - a buffer that finds the device queue EMPTY (the first one, the first after a pause, the first after an underrun) is
//     preceded by `target_ms` of silence, so the following ticks may be late by up to that much;
//   - a buffer that finds MORE than `target_ms + slack_ms` queued is dropped, which bounds the latency (a burst of
//     catch-up frames after a long stall, or an unpaced run);
//   - everything else is queued unchanged. No resampling tricks, no decimation.
// The queue level therefore floats between 0 and target + slack. After a stall longer than the reserve the level may
// settle above the target (silence was primed AND the catch-up audio arrived); `slack_ms` is the knob for that trade-off.
//
// This header is the whole policy: a pure decision function (decide) that the tests drive with a fake queue, and the
// process-wide state and counters behind it (on_buffer, snapshot). src/main/main.cpp applies the decision to SDL;
// src/game/frame_step.cpp publishes the snapshot in the status file. Header-only on purpose: both files and the test
// fixtures (which are built without main.cpp) see the same counters without a new source file in any target.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace sk2::audio_reserve {

constexpr std::uint32_t default_target_ms = 60;  // one missed 33 ms tick plus jitter
constexpr std::uint32_t default_slack_ms = 100;
constexpr std::uint32_t max_target_ms = 500, max_slack_ms = 1000;
constexpr std::uint32_t pause_gap_ms = 500;      // no buffer for longer than this: a pause, not an underrun

struct Settings {
    std::uint32_t target_ms = default_target_ms; // SK2_ROLLBACK_AUDIO_TARGET_MS, 0..500; 0: never prime
    std::uint32_t slack_ms = default_slack_ms;   // SK2_ROLLBACK_AUDIO_SLACK_MS, 0..1000
};

enum class Kind : std::uint8_t {
    pass,     // queue the buffer
    prime,    // the first buffer: silence first, then the buffer
    underrun, // the queue ran empty between two buffers: silence first, then the buffer
    resume,   // empty after a pause (no buffer for more than pause_gap_ms): silence first, then the buffer
    drop,     // too much is queued: the buffer is not queued
};
struct Decision {
    Kind kind = Kind::pass;
    std::uint32_t silence_frames = 0; // output frames of silence to queue before the buffer
    constexpr bool drop() const noexcept { return kind == Kind::drop; }
};
// What the policy remembers from one buffer to the next.
struct State {
    bool started = false;           // a buffer has arrived before
    std::uint64_t last_arrival_us = 0;
};

constexpr std::uint64_t frames_of(std::uint32_t ms, std::uint32_t rate) noexcept { return static_cast<std::uint64_t>(ms) * rate / 1000; }

// The decision for one arriving buffer. Pure: `queued_frames` is what the device queue holds now (output frames), `rate`
// the output rate (frames per second), `now_us` a monotonic clock.
constexpr Decision decide(State& state, std::uint64_t queued_frames, std::uint32_t rate, std::uint64_t now_us, const Settings& settings) noexcept {
    Decision decision;
    const bool was_started = state.started;
    const std::uint64_t gap_us = now_us - state.last_arrival_us;
    state.started = true;
    state.last_arrival_us = now_us;
    if (queued_frames == 0) {
        decision.kind = !was_started ? Kind::prime : gap_us > static_cast<std::uint64_t>(pause_gap_ms) * 1000 ? Kind::resume : Kind::underrun;
        decision.silence_frames = static_cast<std::uint32_t>(frames_of(settings.target_ms, rate));
    } else if (queued_frames > frames_of(settings.target_ms + settings.slack_ms, rate)) {
        decision.kind = Kind::drop;
    }
    return decision;
}

// "0".."max" in decimal, nothing else.
constexpr bool parse_ms(const char* text, std::uint32_t max, std::uint32_t& out) noexcept {
    if (text == nullptr || *text == '\0') return false;
    std::uint32_t value = 0;
    for (const char* at = text; *at != '\0'; ++at) {
        if (*at < '0' || *at > '9') return false;
        value = value * 10 + static_cast<std::uint32_t>(*at - '0');
        if (value > max) return false;
    }
    out = value;
    return true;
}

// Cumulative, since the process started. Levels are the queue length an arriving buffer found.
struct Snapshot {
    bool active = false;             // at least one buffer went through the policy
    std::uint32_t target_ms = 0, slack_ms = 0;
    std::uint64_t buffers = 0;       // buffers that arrived
    std::uint64_t primes = 0;        // first buffer (0 or 1)
    std::uint64_t underruns = 0;     // the queue ran empty between two buffers: heard as a gap
    std::uint64_t resumes = 0;       // empty after a pause
    std::uint64_t drops = 0;         // buffers not queued because more than target + slack was queued
    std::uint64_t silence_ms = 0;    // silence queued by primes, underruns and resumes
    std::uint32_t queued_last_ms = 0, queued_max_ms = 0;
    std::uint32_t queued_low_ms = 0; // lowest level since the queue was last empty: the headroom that was left
    double queued_mean_ms = 0;
    bool settings_valid = true;      // false: an environment value was malformed and its default is used
};

namespace detail {
struct Shared {
    State state;        // touched only by the thread that queues audio
    Settings settings;
    bool configured = false, settings_valid = true;
    std::atomic<bool> active{false};
    std::atomic<std::uint32_t> target_ms{default_target_ms}, slack_ms{default_slack_ms}, valid{1};
    std::atomic<std::uint64_t> buffers{0}, primes{0}, underruns{0}, resumes{0}, drops{0}, silence_frames{0}, silence_rate{48000};
    std::atomic<std::uint64_t> queued_sum_ms{0};
    std::atomic<std::uint32_t> queued_last_ms{0}, queued_max_ms{0}, queued_low_ms{0};
    std::atomic<std::uint64_t> call_max_ns{0}; // the longest host queue call since the last take_call_max_ns()
};
inline Shared& shared() noexcept {
    static Shared instance;
    return instance;
}
} // namespace detail

// The settings from the environment. A malformed value keeps its default and is reported once through `valid`.
inline Settings settings_from_environment(bool& valid) noexcept {
    Settings settings;
    valid = true;
    if (const char* text = std::getenv("SK2_ROLLBACK_AUDIO_TARGET_MS"); text != nullptr && *text != '\0')
        valid = parse_ms(text, max_target_ms, settings.target_ms) && valid;
    if (const char* text = std::getenv("SK2_ROLLBACK_AUDIO_SLACK_MS"); text != nullptr && *text != '\0')
        valid = parse_ms(text, max_slack_ms, settings.slack_ms) && valid;
    return settings;
}

// Records one decision in the counters. Split from on_buffer so that tests can feed it without a clock.
inline void record(const Decision& decision, std::uint64_t queued_frames, std::uint32_t rate) noexcept {
    auto& s = detail::shared();
    const auto level = static_cast<std::uint32_t>(rate ? queued_frames * 1000 / rate : 0);
    s.active.store(true, std::memory_order_relaxed);
    s.buffers.fetch_add(1, std::memory_order_relaxed);
    s.queued_last_ms.store(level, std::memory_order_relaxed);
    s.queued_sum_ms.fetch_add(level, std::memory_order_relaxed);
    if (level > s.queued_max_ms.load(std::memory_order_relaxed)) s.queued_max_ms.store(level, std::memory_order_relaxed);
    switch (decision.kind) {
    case Kind::prime: s.primes.fetch_add(1, std::memory_order_relaxed); break;
    case Kind::underrun: s.underruns.fetch_add(1, std::memory_order_relaxed); break;
    case Kind::resume: s.resumes.fetch_add(1, std::memory_order_relaxed); break;
    case Kind::drop: s.drops.fetch_add(1, std::memory_order_relaxed); break;
    case Kind::pass: break;
    }
    if (decision.silence_frames != 0 || queued_frames == 0) {
        // The queue was empty: the low-water mark starts again from what the queue holds once this buffer is in.
        s.silence_frames.fetch_add(decision.silence_frames, std::memory_order_relaxed);
        s.silence_rate.store(rate, std::memory_order_relaxed);
        s.queued_low_ms.store(static_cast<std::uint32_t>(rate ? static_cast<std::uint64_t>(decision.silence_frames) * 1000 / rate : 0), std::memory_order_relaxed);
    } else if (level < s.queued_low_ms.load(std::memory_order_relaxed)) {
        s.queued_low_ms.store(level, std::memory_order_relaxed);
    }
}

// One arriving buffer, on the thread that queues audio: reads the settings once, decides, counts.
inline Decision on_buffer(std::uint64_t queued_frames, std::uint32_t rate) noexcept {
    auto& s = detail::shared();
    if (!s.configured) {
        s.settings = settings_from_environment(s.settings_valid);
        s.target_ms.store(s.settings.target_ms, std::memory_order_relaxed);
        s.slack_ms.store(s.settings.slack_ms, std::memory_order_relaxed);
        s.valid.store(s.settings_valid ? 1 : 0, std::memory_order_relaxed);
        s.configured = true;
    }
    const auto now_us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    const Decision decision = decide(s.state, queued_frames, rate, now_us, s.settings);
    record(decision, queued_frames, rate);
    return decision;
}

// The duration of one host queue call (main.cpp queue_samples, SDL's device lock included), on the thread that queues audio.
// Measurement only: the per-tick session log reports the longest call of each tick, so a frame that stalls inside the audio
// queue can be told from one that stalls elsewhere.
inline void note_call_ns(std::uint64_t ns) noexcept {
    auto& s = detail::shared();
    auto seen = s.call_max_ns.load(std::memory_order_relaxed);
    while (ns > seen && !s.call_max_ns.compare_exchange_weak(seen, ns, std::memory_order_relaxed)) {}
}
// The longest call since the previous take (0: none), and starts again. Any thread.
inline std::uint64_t take_call_max_ns() noexcept { return detail::shared().call_max_ns.exchange(0, std::memory_order_relaxed); }

// Any thread.
inline Snapshot snapshot() noexcept {
    const auto& s = detail::shared();
    Snapshot result;
    result.active = s.active.load(std::memory_order_relaxed);
    result.target_ms = s.target_ms.load(std::memory_order_relaxed);
    result.slack_ms = s.slack_ms.load(std::memory_order_relaxed);
    result.buffers = s.buffers.load(std::memory_order_relaxed);
    result.primes = s.primes.load(std::memory_order_relaxed);
    result.underruns = s.underruns.load(std::memory_order_relaxed);
    result.resumes = s.resumes.load(std::memory_order_relaxed);
    result.drops = s.drops.load(std::memory_order_relaxed);
    const auto rate = s.silence_rate.load(std::memory_order_relaxed);
    result.silence_ms = rate ? s.silence_frames.load(std::memory_order_relaxed) * 1000 / rate : 0;
    result.queued_last_ms = s.queued_last_ms.load(std::memory_order_relaxed);
    result.queued_max_ms = s.queued_max_ms.load(std::memory_order_relaxed);
    result.queued_low_ms = s.queued_low_ms.load(std::memory_order_relaxed);
    result.queued_mean_ms = result.buffers ? static_cast<double>(s.queued_sum_ms.load(std::memory_order_relaxed)) / static_cast<double>(result.buffers) : 0.0;
    result.settings_valid = s.valid.load(std::memory_order_relaxed) != 0;
    return result;
}

} // namespace sk2::audio_reserve
