// The host audio reserve policy of a paced rollback session (include/sk2_audio_reserve.hpp) against a fake device queue.
// The policy is a pure function, so the queue, the clock and the session are models here: the device drains one
// microsecond of audio per microsecond, a tick delivers two buffers per simulated frame at the instant it runs, and a late
// tick is followed by the session's catch-up frames. Nothing in this file touches SDL or the game.
#include "sk2_audio_reserve.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace sk2::audio_reserve;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }

constexpr std::uint32_t rate = 48000;
constexpr std::uint64_t period_us = 33'333;                // one 30 Hz tick
constexpr std::uint64_t buffer_us[2] = {16'667, 16'666};   // the two buffers of a frame

// The device queue as a length in microseconds of audio. `arrive` is the host glue of src/main/main.cpp reduced to its
// arithmetic: ask the policy, queue the silence, queue the buffer unless it is dropped.
struct Device {
    Settings settings;
    State state;
    std::uint64_t now_us = 1'000'000, queued_us = 0;
    std::uint64_t buffers = 0, primes = 0, underruns = 0, resumes = 0, drops = 0, silence_us = 0, starved_us = 0;
    std::uint64_t level_min_us = UINT64_MAX, level_max_us = 0; // what arriving buffers found
    std::vector<Kind> kinds;

    void advance(std::uint64_t us) {
        if (state.started && us > queued_us) starved_us += us - queued_us; // after the first buffer: the device played nothing for this long
        queued_us -= std::min(queued_us, us);
        now_us += us;
    }
    void arrive(std::uint64_t length_us) {
        const std::uint64_t queued_frames = queued_us * rate / 1'000'000;
        const Decision decision = decide(state, queued_frames, rate, now_us, settings);
        ++buffers;
        kinds.push_back(decision.kind);
        level_min_us = std::min(level_min_us, queued_us);
        level_max_us = std::max(level_max_us, queued_us);
        if (decision.kind == Kind::prime) ++primes;
        if (decision.kind == Kind::underrun) ++underruns;
        if (decision.kind == Kind::resume) ++resumes;
        require((decision.silence_frames != 0) == (queued_frames == 0 && settings.target_ms != 0), "silence is queued exactly when the queue is empty");
        require(decision.drop() == (decision.kind == Kind::drop) && !(decision.drop() && decision.silence_frames), "a dropped buffer carries no silence");
        const std::uint64_t silence = static_cast<std::uint64_t>(decision.silence_frames) * 1'000'000 / rate;
        silence_us += silence;
        queued_us += silence;
        if (decision.drop()) { ++drops; return; }
        queued_us += length_us;
    }
    void frame() { arrive(buffer_us[0]); arrive(buffer_us[1]); }
    void reset_levels() { level_min_us = UINT64_MAX; level_max_us = 0; }
};

// A paced session: tick k is due at k * period; `late_us(k)` delays its start. A tick simulates the frame that is due and,
// when it is behind, up to `max_catchup` more (the session's running-ahead frames, which are audible).
struct Session {
    Device device;
    std::uint64_t start_us = 0, head = 0;
    unsigned max_catchup = 2;
    explicit Session(const Settings& settings = {}) { device.settings = settings; start_us = device.now_us; }
    // Runs one tick at `at_us` (absolute, not earlier than now). Returns the frames it simulated.
    unsigned tick_at(std::uint64_t at_us) {
        require(at_us >= device.now_us, "the model went back in time");
        device.advance(at_us - device.now_us);
        const std::uint64_t due = (device.now_us - start_us) / period_us + 1; // frames that should exist by now
        unsigned frames = 0;
        while (head < due && frames < 1 + max_catchup) {
            device.frame();
            ++head;
            ++frames;
        }
        return frames;
    }
    std::uint64_t due_time(std::uint64_t tick) const { return start_us + tick * period_us; }
};

void basics() {
    std::uint32_t value = 7;
    require(parse_ms("0", 500, value) && value == 0 && parse_ms("60", 500, value) && value == 60 && parse_ms("500", 500, value) && value == 500,
            "parse_ms refused a valid value");
    for (const char* bad : {"", "501", "-1", "+5", " 60", "60 ", "6o", "0x10", "99999999999999999999"}) {
        value = 7;
        require(!parse_ms(bad, 500, value) && value == 7, std::string("parse_ms accepted '") + bad + "'");
    }
    require(!parse_ms(nullptr, 500, value), "parse_ms accepted a null pointer");

    const Settings settings;
    require(settings.target_ms == 60 && settings.slack_ms == 100, "the defaults are 60 ms and 100 ms");
    State state;
    // The first buffer finds an empty queue: prime with exactly the target.
    Decision decision = decide(state, 0, rate, 5'000'000, settings);
    require(decision.kind == Kind::prime && decision.silence_frames == 2880 && !decision.drop(), "the first buffer did not prime 60 ms");
    // Anything between one frame and the limit is queued untouched; the limit itself (target + slack) still is.
    const std::uint64_t limit = frames_of(160, rate);
    require(limit == 7680, "160 ms at 48 kHz is 7680 frames");
    for (std::uint64_t queued = 1; queued <= limit; queued += queued < 64 ? 1 : 61) {
        decision = decide(state, queued, rate, 5'010'000, settings);
        require(decision.kind == Kind::pass && decision.silence_frames == 0, "a buffer below target + slack was not passed at " + std::to_string(queued));
    }
    require(decide(state, limit, rate, 5'010'000, settings).kind == Kind::pass, "a buffer at exactly target + slack was dropped");
    require(decide(state, limit + 1, rate, 5'010'000, settings).kind == Kind::drop, "a buffer above target + slack was queued");
    require(decide(state, limit * 10, rate, 5'010'000, settings).drop(), "a buffer far above the limit was queued");
    // Empty again shortly after a buffer: an underrun, primed again. Empty after a long silence: a pause.
    decision = decide(state, 0, rate, 5'050'000, settings);
    require(decision.kind == Kind::underrun && decision.silence_frames == 2880, "an empty queue between two buffers is an underrun with a new reserve");
    decision = decide(state, 0, rate, 5'050'000 + 500'000, settings);
    require(decision.kind == Kind::underrun, "a gap of exactly 500 ms still counts as an underrun");
    decision = decide(state, 0, rate, 5'550'000 + 500'001, settings);
    require(decision.kind == Kind::resume && decision.silence_frames == 2880, "an empty queue after a pause is a resume with a new reserve");
    // A dropped buffer is an arrival too: the pause clock runs from it.
    require(decide(state, limit + 1, rate, 7'000'000, settings).drop(), "drop");
    require(decide(state, 0, rate, 7'400'000, settings).kind == Kind::underrun, "the pause clock ignored a dropped buffer");
    // Other rates and settings scale; a target of 0 never queues silence but still reports the empty queue.
    Settings other{20, 30};
    State fresh;
    decision = decide(fresh, 0, 44100, 1, other);
    require(decision.kind == Kind::prime && decision.silence_frames == 882, "20 ms at 44.1 kHz is 882 frames");
    require(decide(fresh, 2205, 44100, 2, other).kind == Kind::pass && decide(fresh, 2206, 44100, 3, other).kind == Kind::drop, "the limit does not follow the settings");
    Settings none{0, 100};
    State bare;
    decision = decide(bare, 0, rate, 1, none);
    require(decision.kind == Kind::prime && decision.silence_frames == 0, "a target of 0 queued silence");
    require(decide(bare, 0, rate, 2, none).kind == Kind::underrun, "a target of 0 hides underruns");
    // constexpr: usable at compile time, so it cannot read a clock or a global.
    constexpr auto compile_time = [] { State s; return decide(s, 0, 48000, 0, Settings{}).silence_frames; }();
    static_assert(compile_time == 2880);
}

// Three minutes on time, each tick up to 3 ms late or early (a fixed pseudo-random pattern): one prime, nothing else.
void steady() {
    Session session;
    std::uint64_t jitter_state = 12345;
    std::uint64_t previous = 0;
    for (std::uint64_t tick = 0; tick < 5400; ++tick) {
        jitter_state = jitter_state * 6364136223846793005ull + 1442695040888963407ull;
        const std::uint64_t late = 3'000 + (jitter_state >> 33) % 3'001; // 3..6 ms after the due time: +-1.5 ms around a 4.5 ms mean
        const std::uint64_t at = std::max(session.due_time(tick) + late, previous);
        require(session.tick_at(at) == 1, "a tick on time simulated more than its own frame at tick " + std::to_string(tick));
        previous = at;
        if (tick == 0) session.device.reset_levels();
    }
    const Device& d = session.device;
    require(d.buffers == 10800 && d.primes == 1 && d.underruns == 0 && d.resumes == 0 && d.drops == 0 && d.starved_us == 0,
            "steady: primes " + std::to_string(d.primes) + ", underruns " + std::to_string(d.underruns) + ", drops " + std::to_string(d.drops));
    require(d.silence_us == 60'000, "steady: the reserve was primed with " + std::to_string(d.silence_us) + " us");
    // The first buffer of a tick finds target minus the jitter, the second one buffer more.
    require(d.level_min_us >= 60'000 - 3'100 && d.level_min_us <= 60'000 && d.level_max_us <= 60'000 + 16'667 + 3'100,
            "steady: levels " + std::to_string(d.level_min_us) + ".." + std::to_string(d.level_max_us) + " us");
}

struct LateResult { std::uint64_t underruns, drops, starved_us, level_after_us, later_min_us, later_max_us, later_drops, later_underruns; unsigned frames_in_late_tick; };
// Tick 100 starts `periods` tick lengths late; everything before and after is on time.
LateResult late_by(unsigned periods, const Settings& settings = {}) {
    Session session(settings);
    for (std::uint64_t tick = 0; tick < 100; ++tick) session.tick_at(session.due_time(tick));
    require(session.device.primes == 1 && session.device.underruns == 0 && session.device.drops == 0, "late: the run-in was not clean");
    LateResult result{};
    result.frames_in_late_tick = session.tick_at(session.due_time(100) + periods * period_us + 100);
    // The session is still behind after a stall that its catch-up limit does not cover: the next ticks run at once.
    while (session.head < (session.device.now_us - session.start_us) / period_us + 1) session.tick_at(session.device.now_us);
    result.underruns = session.device.underruns;
    result.drops = session.device.drops;
    result.starved_us = session.device.starved_us;
    result.level_after_us = session.device.queued_us;
    session.device.reset_levels();
    const std::uint64_t next = (session.device.now_us - session.start_us) / period_us + 1;
    for (std::uint64_t tick = next; tick < next + 300; ++tick) session.tick_at(session.due_time(tick));
    result.later_min_us = session.device.level_min_us;
    result.later_max_us = session.device.level_max_us;
    result.later_drops = session.device.drops - result.drops;
    result.later_underruns = session.device.underruns - result.underruns;
    require(session.device.primes == 1 && session.device.resumes == 0, "late: a stall of a few ticks was taken for a start or a pause");
    return result;
}

void late_ticks() {
    // One period late: the 60 ms reserve covers it. Nothing is heard, nothing is dropped, and the catch-up frame brings the
    // queue back to where it was.
    {
        const LateResult r = late_by(1);
        require(r.frames_in_late_tick == 2, "late by 1: the late tick simulated " + std::to_string(r.frames_in_late_tick) + " frames");
        require(r.underruns == 0 && r.drops == 0 && r.starved_us == 0, "late by 1: the reserve did not cover one missed tick");
        require(r.later_underruns == 0 && r.later_drops == 0, "late by 1: trouble afterwards");
        require(r.later_min_us >= 59'000 && r.later_min_us <= 60'000, "late by 1: the reserve settled at " + std::to_string(r.later_min_us) + " us, not at the target");
    }
    // Two periods late: the queue runs dry for a few milliseconds (one underrun), the reserve is primed again, and the three
    // frames of the late tick are all queued. The level then stays above the target but inside target + slack: no drops.
    {
        const LateResult r = late_by(2);
        require(r.frames_in_late_tick == 3, "late by 2: the late tick simulated " + std::to_string(r.frames_in_late_tick) + " frames");
        require(r.underruns == 1 && r.drops == 0, "late by 2: underruns " + std::to_string(r.underruns) + ", drops " + std::to_string(r.drops));
        require(r.starved_us >= 6'000 && r.starved_us <= 7'500, "late by 2: the device was silent for " + std::to_string(r.starved_us) + " us");
        require(r.later_underruns == 0 && r.later_drops == 0, "late by 2: trouble afterwards");
        require(r.later_min_us >= 120'000 && r.later_max_us <= 160'000, "late by 2: levels afterwards " + std::to_string(r.later_min_us) + ".." + std::to_string(r.later_max_us) + " us");
    }
    // Three periods late: one underrun, and the burst of four frames no longer fits: at most two buffers are dropped. The
    // level never exceeds target + slack by more than the one buffer that was let in at the limit.
    {
        const LateResult r = late_by(3);
        require(r.underruns == 1 && r.drops >= 1 && r.drops <= 2, "late by 3: underruns " + std::to_string(r.underruns) + ", drops " + std::to_string(r.drops));
        require(r.starved_us >= 39'000 && r.starved_us <= 41'000, "late by 3: the device was silent for " + std::to_string(r.starved_us) + " us");
        require(r.level_after_us <= 160'000 + 16'667, "late by 3: " + std::to_string(r.level_after_us) + " us queued after the burst");
        // The queue sits at the limit: the next tick may lose one more buffer, then the level is stable below it.
        require(r.later_underruns == 0 && r.later_drops <= 1 && r.later_max_us <= 160'000 + 200, "late by 3: afterwards drops " + std::to_string(r.later_drops) + ", level up to " + std::to_string(r.later_max_us) + " us");
    }
    // A smaller slack trades dropped catch-up audio for a level that returns close to the target.
    {
        const LateResult r = late_by(2, Settings{60, 40});
        require(r.underruns == 1 && r.drops >= 1, "late by 2, slack 40: nothing was dropped");
        require(r.later_underruns == 0 && r.later_drops == 0 && r.later_max_us <= 100'000, "late by 2, slack 40: levels afterwards up to " + std::to_string(r.later_max_us) + " us");
    }
    // A larger target covers two missed ticks without a gap.
    {
        const LateResult r = late_by(2, Settings{100, 100});
        require(r.underruns == 0 && r.drops == 0 && r.starved_us == 0, "late by 2, target 100: the reserve did not cover two missed ticks");
    }
}

// A pause (no tick for two seconds, then on time again without catch-up) is a resume, not an underrun.
void paused_session() {
    Session session;
    for (std::uint64_t tick = 0; tick < 50; ++tick) session.tick_at(session.due_time(tick));
    session.device.advance(2'000'000);
    session.start_us = session.device.now_us - session.head * period_us; // the session re-anchors its deadlines after a pause
    const std::uint64_t first = session.head;
    for (std::uint64_t tick = first; tick < first + 50; ++tick) session.tick_at(session.due_time(tick));
    const Device& d = session.device;
    require(d.primes == 1 && d.resumes == 1 && d.underruns == 0 && d.drops == 0, "pause: resumes " + std::to_string(d.resumes) + ", underruns " + std::to_string(d.underruns));
    require(d.silence_us == 120'000, "pause: the reserve was not primed again");
}

// An unpaced run produces audio ten times faster than the device plays it: the queue stays bounded, the surplus is dropped.
void flood() {
    Session session;
    session.max_catchup = 0;
    for (unsigned frame = 0; frame < 3000; ++frame) {
        session.device.advance(period_us / 10);
        session.device.frame();
        require(session.device.queued_us <= 160'000 + 16'667 + 21, "flood: " + std::to_string(session.device.queued_us) + " us queued");
    }
    const Device& d = session.device;
    require(d.primes == 1 && d.underruns == 0 && d.drops > 5000 && d.starved_us == 0, "flood: drops " + std::to_string(d.drops) + ", underruns " + std::to_string(d.underruns));
}

void set_environment(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value) setenv(name, value, 1); else unsetenv(name);
#endif
}

// The process-wide state behind src/main/main.cpp and the status file: settings from the environment, counters, snapshot.
void shared_state() {
    bool valid = false;
    set_environment("SK2_ROLLBACK_AUDIO_TARGET_MS", "");
    set_environment("SK2_ROLLBACK_AUDIO_SLACK_MS", "");
    Settings settings = settings_from_environment(valid);
    require(valid && settings.target_ms == 60 && settings.slack_ms == 100, "defaults from an empty environment");
    set_environment("SK2_ROLLBACK_AUDIO_TARGET_MS", "600");
    settings = settings_from_environment(valid);
    require(!valid && settings.target_ms == 60, "a target above 500 was accepted");
    set_environment("SK2_ROLLBACK_AUDIO_TARGET_MS", "80");
    set_environment("SK2_ROLLBACK_AUDIO_SLACK_MS", "abc");
    settings = settings_from_environment(valid);
    require(!valid && settings.target_ms == 80 && settings.slack_ms == 100, "a malformed slack was accepted or spoiled the target");
    set_environment("SK2_ROLLBACK_AUDIO_SLACK_MS", "40");
    settings = settings_from_environment(valid);
    require(valid && settings.target_ms == 80 && settings.slack_ms == 40, "80 / 40 from the environment");

    Snapshot before = snapshot();
    require(!before.active && before.buffers == 0, "the counters were not zero before the first buffer");
    // on_buffer reads the environment once: 80 / 40.
    Decision decision = on_buffer(0, rate);
    require(decision.kind == Kind::prime && decision.silence_frames == 3840, "on_buffer did not prime 80 ms");
    set_environment("SK2_ROLLBACK_AUDIO_TARGET_MS", "10"); // later changes are not read
    decision = on_buffer(3840 + 800, rate);
    require(decision.kind == Kind::pass, "the second buffer was not passed");
    decision = on_buffer(4000, rate);
    require(decision.kind == Kind::pass, "the third buffer was not passed");
    decision = on_buffer(frames_of(120, rate) + 1, rate);
    require(decision.drop(), "a buffer above 80 + 40 ms was not dropped");
    decision = on_buffer(0, rate);
    require(decision.kind == Kind::underrun && decision.silence_frames == 3840, "the underrun was not primed with the first settings");
    const Snapshot s = snapshot();
    require(s.active && s.settings_valid && s.target_ms == 80 && s.slack_ms == 40, "snapshot: settings");
    require(s.buffers == 5 && s.primes == 1 && s.underruns == 1 && s.resumes == 0 && s.drops == 1 && s.silence_ms == 160, "snapshot: counters");
    require(s.queued_last_ms == 0 && s.queued_max_ms == 120 && s.queued_low_ms == 80, "snapshot: levels " + std::to_string(s.queued_last_ms) + "/" + std::to_string(s.queued_max_ms) + "/" + std::to_string(s.queued_low_ms));
    require(s.queued_mean_ms > 59.7 && s.queued_mean_ms < 59.9, "snapshot: mean level"); // (0 + 96 + 83 + 120 + 0) / 5
    // The low-water mark is the smallest level since the queue was last empty.
    on_buffer(frames_of(70, rate), rate);
    on_buffer(frames_of(31, rate), rate);
    on_buffer(frames_of(55, rate), rate);
    require(snapshot().queued_low_ms == 31 && snapshot().queued_last_ms == 55, "snapshot: low-water mark");
}
} // namespace

int main() {
    try {
        basics();
        steady();
        late_ticks();
        paused_session();
        flood();
        shared_state();
    } catch (const std::exception& error) {
        std::cerr << "audio reserve test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "audio reserve tests passed\n";
    return 0;
}
