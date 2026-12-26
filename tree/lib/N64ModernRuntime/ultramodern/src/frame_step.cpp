#include "ultramodern/frame_step.hpp"
#include "ultramodern/ultramodern.hpp"

#include <condition_variable>
#include <algorithm>
#include <limits>
#include <mutex>
#include <array>
#include <cstdio>

extern std::atomic_bool exited;
namespace ultramodern::frame_step {
namespace {
std::atomic<bool> active{false}, continuous{false}, boundary_seen{false}, settled{false}, stopped{false};
std::atomic<bool> finish_requested{false}, presentation_allowed{false}, coordinator_started{false};
// A quit asked for from outside the guest threads, to be carried out by the coordinator (defer_quit). Deliberately not `finish_requested`: that one is part of
// the quiescence a checkpoint save or a restore dry run demands, and a quit that lands in the middle of a session tick must not make them refuse.
std::atomic<bool> quit_deferred{false};
std::atomic<std::uint32_t> presentation_readers{0};
std::atomic<std::uint64_t> permits{0}, admitted{0}, completed{0}, vis{0}, clock_ticks{0};
std::atomic<std::uint64_t> outstanding{0}, task_serial{0}, wake_serial{0};
std::mutex wait_mutex;
std::condition_variable changed;
PTR(OSThread) admission_waiter = NULLPTR; // Guest baton ownership only.
void (*vi_callback)() = nullptr;
void (*timer_callback)(RDRAM_ARG std::uint64_t) = nullptr;
bool neutral_service_inputs = false;
std::atomic<const char*> failure{""};
std::mutex context_mutex;
std::array<UltraThreadContext*, 512> contexts{};
struct PollContinuation {
    PTR(OSThread) thread = NULLPTR;
    UltraThreadContext* context = nullptr;
};
std::array<PollContinuation, 512> poll_waiters{};
std::atomic<std::uint32_t> polling{0};
SettleObserver settle_observer = nullptr; // Parked-site audit; installed before runtime threads start.
std::atomic<std::uint8_t> pending_op{0};
OperationHandler operation_handler = nullptr; // Checkpoint core; installed before runtime threads start.
FrontierHook frontier_hook = nullptr;
session::Hook session_hook = nullptr; // Rollback session driver; installed before runtime threads start.
bool park_tracking = false;
std::mutex checkpoint_mutex;
CheckpointStatus checkpoint_value;
// Hidden frames: the frames numbered <= hidden_until are hidden output. Set under the paused frontier by a step request,
// cleared by restore and continue; read on guest/idle batons and, via the action's captured flag, on the gfx thread.
std::atomic<std::uint64_t> hidden_until{0};
// Muted frames: the audio (and every other one-shot host output, see hidden::muted) of the frames numbered
// <= audio_muted_until is not given to the host. A step request sets it together with hidden_until; a rollback session
// sets the two apart (session::step): a re-simulated frame is hidden AND muted, a catch-up frame is hidden but heard.
std::atomic<std::uint64_t> audio_muted_until{0};
std::atomic<std::uint64_t> restore_count{0}, restore_frontier{0}; // see restore_mark()
std::atomic<bool> render_to_ram_off{false};
struct HiddenTotals {
    std::atomic<std::uint64_t> frames{0}, skipped{0}, anyway{0}, screens{0}, audio{0}, write_calls{0}, write_bytes{0};
} hidden_totals;
void note_request() noexcept; // timing: the controller's step request (defined with the timing state)
}
void enable(bool replay_inputs) {
    neutral_service_inputs = replay_inputs;
    if (active.exchange(true)) throw std::runtime_error("frame stepping already initialized");
    initialize_ingress();
    presentation_allowed.store(true, std::memory_order_release);
}
bool enabled() noexcept { return active.load(std::memory_order_relaxed); }
bool replay_inputs() noexcept { return neutral_service_inputs; }
void set_callbacks(void (*vi)(), void (*timers)(RDRAM_ARG std::uint64_t)) {
    vi_callback = vi;
    timer_callback = timers;
}
bool begin_boot() {
    presentation_allowed.store(false, std::memory_order_seq_cst);
    std::unique_lock lock(wait_mutex);
    while (presentation_readers.load(std::memory_order_seq_cst) != 0 && !exited.load())
        changed.wait_for(lock, std::chrono::milliseconds(10));
    return !exited.load();
}
void cancel_boot() noexcept { presentation_allowed.store(true, std::memory_order_seq_cst); }
void retain_thread(UltraThreadContext* context) {
    if (!enabled()) return;
    std::unique_lock lock(context_mutex);
    if (exited.load()) throw thread_terminated{};
    for (auto& slot : contexts) if (!slot) {
        // Publish cleanup ownership before quit can see/wake this context.
        context->frame_step_registered.store(true, std::memory_order_release);
        slot = context;
        return;
    }
    lock.unlock();
    fail("frame-step guest context capacity exceeded");
}
void release_thread(UltraThreadContext* context) noexcept {
    if (!enabled()) return;
    std::lock_guard lock(context_mutex);
    for (auto& waiter : poll_waiters) if (waiter.context == context) {
        waiter = {};
        context->frame_step_poll_waiting.store(false, std::memory_order_release);
        polling.fetch_sub(1, std::memory_order_release);
    }
    for (auto& slot : contexts) if (slot == context) { slot = nullptr; return; }
}
bool threads_pending() noexcept {
    std::lock_guard lock(context_mutex);
    for (auto* slot : contexts) if (slot) return true;
    return false;
}
void wake_threads() noexcept {
    if (!enabled()) return;
    std::lock_guard lock(context_mutex);
    for (auto* context : contexts) if (context) context->running.signal();
}
std::array<UltraThreadContext*, 512> thread_contexts() noexcept {
    std::lock_guard lock(context_mutex);
    return contexts;
}
void set_settle_observer(SettleObserver observer) {
    if (observer && !enabled()) throw std::runtime_error("site audit requires frame stepping");
    settle_observer = observer;
}
bool site_audit_enabled() noexcept { return settle_observer != nullptr || park_tracking; }
void set_park_tracking(bool enabled) noexcept { park_tracking = enabled; }
void set_operation_handler(OperationHandler handler) noexcept { operation_handler = handler; }
void set_frontier_hook(FrontierHook hook) noexcept { frontier_hook = hook; }
CounterState counters_get() noexcept {
    return {admitted.load(std::memory_order_acquire), completed.load(std::memory_order_acquire),
            vis.load(std::memory_order_acquire), clock_ticks.load(std::memory_order_acquire),
            task_serial.load(std::memory_order_acquire), admission_waiter};
}
void counters_set(const CounterState& state) noexcept {
    admitted.store(state.admitted, std::memory_order_release);
    completed.store(state.completed, std::memory_order_release);
    vis.store(state.logical_vis, std::memory_order_release);
    clock_ticks.store(state.logical_ticks, std::memory_order_release);
    task_serial.store(state.task_serial, std::memory_order_release);
    admission_waiter = state.admission_waiter;
    permits.store(0, std::memory_order_release);
    continuous.store(false, std::memory_order_release);
    hidden_until.store(0, std::memory_order_release); // a restored branch is visible unless a new step says otherwise
    audio_muted_until.store(0, std::memory_order_release);
    restore_frontier.store(state.completed, std::memory_order_release);
    restore_count.fetch_add(1, std::memory_order_release);
}
RestoreMark restore_mark() noexcept {
    return {restore_count.load(std::memory_order_acquire), restore_frontier.load(std::memory_order_acquire)};
}
QuiescenceView quiescence() noexcept {
    QuiescenceView view;
    view.permits = permits.load(std::memory_order_acquire);
    view.outstanding = outstanding.load(std::memory_order_acquire);
    view.polling = polling.load(std::memory_order_acquire);
    view.continuous = continuous.load(std::memory_order_acquire);
    view.boundary_seen = boundary_seen.load(std::memory_order_acquire);
    view.finish_requested = finish_requested.load(std::memory_order_acquire);
    view.stopped = stopped.load(std::memory_order_acquire);
    view.ingress_pending = ingress_pending();
    return view;
}
CheckpointStatus checkpoint_status() {
    std::lock_guard lock(checkpoint_mutex);
    return checkpoint_value;
}
void set_checkpoint_status(const CheckpointStatus& status) {
    std::lock_guard lock(checkpoint_mutex);
    checkpoint_value = status;
}
namespace {
bool request_operation(std::uint8_t operation) noexcept {
    if (!operation_handler || !status().paused) return false;
    std::uint8_t none = 0;
    if (!pending_op.compare_exchange_strong(none, operation)) return false;
    settled.store(false, std::memory_order_release); // Never advertise a pause while the operation is queued or running.
    wake();
    return true;
}
}
bool request_checkpoint() noexcept { return request_operation(operation_checkpoint); }
bool request_restore(bool verify_only) noexcept { return request_operation(verify_only ? operation_verify : operation_restore); }
// The empty critical section orders the serial bump before any waiter that already evaluated its predicate: such a waiter
// holds wait_mutex until it is blocked, so the notify below cannot fall into the gap and cost a full 10 ms timeout.
void wake() noexcept {
    wake_serial.fetch_add(1, std::memory_order_release);
    { std::lock_guard<std::mutex> ordered(wait_mutex); }
    changed.notify_all();
}
void stop() noexcept { stopped.store(true); wake(); }
void finish_after_drain() noexcept { finish_requested.store(true); request_pause(); }
bool defer_quit() noexcept {
    if (!active.load(std::memory_order_relaxed) || !coordinator_started.load(std::memory_order_acquire) || exited.load() || is_game_thread()) return false;
    quit_deferred.store(true);
    wake();
    return true;
}
void reader_started() noexcept { outstanding.fetch_add(1, std::memory_order_release); }
bool begin_presentation() noexcept {
    if (!presentation_allowed.load(std::memory_order_seq_cst)) return false;
    presentation_readers.fetch_add(1, std::memory_order_seq_cst);
    if (presentation_allowed.load(std::memory_order_seq_cst)) return true;
    presentation_readers.fetch_sub(1, std::memory_order_seq_cst);
    wake();
    return false;
}
void end_presentation() noexcept { presentation_readers.fetch_sub(1, std::memory_order_seq_cst); wake(); }
void fail(const char* reason) {
    failure.store(reason, std::memory_order_release);
    std::fprintf(stderr, "Frame stepping failed: %s\n", reason);
    quit();
    if (is_game_thread()) throw thread_terminated{};
    throw Failure{};
}
bool request_steps(std::uint64_t count, std::uint64_t hidden) noexcept {
    if (!status().paused || count == 0 || count > 1000000 || hidden > count) return false;
    // Published before the permits: nothing runs while paused, and a guest woken by the permits must see the mode.
    const auto until = completed.load(std::memory_order_acquire) + hidden;
    const auto previous = hidden_until.exchange(until, std::memory_order_acq_rel);
    const auto previous_audio = audio_muted_until.exchange(until, std::memory_order_acq_rel); // a hidden frame of a batch is silent
    std::uint64_t empty = 0;
    if (!permits.compare_exchange_strong(empty, count)) {
        hidden_until.store(previous, std::memory_order_release);
        audio_muted_until.store(previous_audio, std::memory_order_release);
        return false;
    }
    note_request();
    settled.store(false, std::memory_order_release);
    wake();
    return true;
}
namespace session {
void set_hook(Hook hook) noexcept { session_hook = hook; }
bool step(bool hide_video, bool mute_audio) noexcept {
    const auto now = completed.load(std::memory_order_acquire);
    hidden_until.store(now + (hide_video ? 1 : 0), std::memory_order_release);
    audio_muted_until.store(now + (mute_audio ? 1 : 0), std::memory_order_release);
    std::uint64_t empty = 0;
    if (!permits.compare_exchange_strong(empty, 1)) return false;
    note_request();
    settled.store(false, std::memory_order_release);
    return true;
}
bool step(bool hidden) noexcept { return step(hidden, hidden); }
} // namespace session
void request_pause() noexcept {
    continuous.store(false); permits.store(0); settled.store(false); wake();
}
void request_continue() noexcept {
    hidden_until.store(0, std::memory_order_release); // continuous admission is always visible
    audio_muted_until.store(0, std::memory_order_release); // and audible
    permits.store(0); continuous.store(true); settled.store(false); wake();
}
Status status() noexcept {
    Status result;
    result.enabled = enabled();
    result.booting = !boundary_seen.load(std::memory_order_acquire);
    result.running = continuous.load(std::memory_order_acquire);
    result.stopped = stopped.load(std::memory_order_acquire);
    result.admitted = admitted.load(std::memory_order_acquire);
    result.completed = completed.load(std::memory_order_acquire);
    result.pending = permits.load(std::memory_order_acquire);
    result.logical_vis = vis.load(std::memory_order_acquire);
    result.logical_ticks = clock_ticks.load(std::memory_order_acquire);
    result.error = failure.load(std::memory_order_acquire);
    // Control publication can race the idle frontier's final settled store.
    // Never advertise a pause across an accepted pending admission.
    result.paused = settled.load(std::memory_order_acquire) && !result.booting && !result.running &&
        !result.stopped && !result.error[0] && result.pending == 0 && result.admitted == result.completed &&
        outstanding.load(std::memory_order_acquire) == 0 && polling.load(std::memory_order_acquire) == 0 &&
        permits.load(std::memory_order_acquire) == 0 &&
        !continuous.load(std::memory_order_acquire);
    return result;
}
std::uint64_t ticks() noexcept { return clock_ticks.load(std::memory_order_relaxed); }
std::uint64_t tasks_pending() noexcept { return outstanding.load(std::memory_order_acquire); }
std::uint64_t task_submitted() noexcept {
    reader_started();
    return task_serial.fetch_add(1, std::memory_order_relaxed) + 1;
}
void task_retired() noexcept { outstanding.fetch_sub(1, std::memory_order_release); wake(); }
// ---- measurement (SK2_CHECKPOINT_TIMING); never read back, never affects state ---------------------------------------
namespace {
struct TimingState {
    std::atomic<bool> on{false};
    std::mutex lock;
    std::FILE* file = nullptr;
    std::uint64_t lines = 0;
    // Written only while holding the guest baton (admission, frame completion, idle settle).
    std::uint64_t admit_ns = 0, first_admit_ns = 0, last_complete_ns = 0, frames = 0;
    bool admit_hidden = false;
    std::uint64_t hidden_frames = 0, skipped_lists = 0, skipped_screens = 0; // this batch (settle bookkeeping)
    std::atomic<std::uint64_t> request_ns{0}; // the controller's step request (control thread)
    std::atomic<std::uint64_t> render_ns{0}, render_calls{0}, render_hidden_ns{0}, render_hidden_calls{0};
    std::atomic<std::uint64_t> write_ns{0}; // time spent in write(): this file's own I/O, which runs on the thread that writes
} tstate;
std::uint64_t steady_ns() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
void note_request() noexcept {
    if (tstate.on.load(std::memory_order_acquire)) tstate.request_ns.store(steady_ns(), std::memory_order_release);
}
void note_admission(bool hidden_frame) noexcept {
    tstate.admit_ns = steady_ns();
    tstate.admit_hidden = hidden_frame;
    if (hidden_frame) ++tstate.hidden_frames;
    if (!tstate.first_admit_ns) tstate.first_admit_ns = tstate.admit_ns;
}
void note_frame_complete(std::uint64_t completed_after) noexcept {
    const auto now = steady_ns();
    // Time the idle coordinator spent before this admission: from the step request for the first frame of a batch, from the
    // previous frame's completion otherwise. It holds the VI ticks and renders the frame's main thread waits for.
    const auto reference = tstate.frames ? tstate.last_complete_ns : tstate.request_ns.load(std::memory_order_acquire);
    const auto gap = reference && tstate.admit_ns > reference ? tstate.admit_ns - reference : 0;
    tstate.last_complete_ns = now;
    ++tstate.frames;
    try {
        timing::write("{\"type\":\"frame\",\"completed\":" + std::to_string(completed_after) +
                      ",\"hidden\":" + (tstate.admit_hidden ? "true" : "false") +
                      ",\"gap_before_ns\":" + std::to_string(gap) +
                      ",\"admit_to_complete_ns\":" + std::to_string(now - tstate.admit_ns) + "}");
    } catch (...) {}
}
// `at` is the clock when idle reached the frontier (before the observers and the frontier hook ran).
void note_settle(std::uint64_t at, std::uint64_t observer_ns, std::uint64_t hook_ns, std::uint64_t completed_now) noexcept {
    if (tstate.frames) {
        const auto request = tstate.request_ns.load(std::memory_order_acquire);
        const auto skipped_lists = hidden_totals.skipped.load(std::memory_order_relaxed);
        const auto skipped_screens = hidden_totals.screens.load(std::memory_order_relaxed);
        try {
            timing::write("{\"type\":\"settle\",\"completed\":" + std::to_string(completed_now) +
                ",\"frames\":" + std::to_string(tstate.frames) +
                ",\"hidden_frames\":" + std::to_string(tstate.hidden_frames) +
                ",\"visible_frames\":" + std::to_string(tstate.frames - tstate.hidden_frames) +
                ",\"request_to_settle_ns\":" + std::to_string(request && at > request ? at - request : 0) +
                ",\"admit_to_settle_ns\":" + std::to_string(at - tstate.first_admit_ns) +
                ",\"complete_to_settle_ns\":" + std::to_string(at - tstate.last_complete_ns) +
                ",\"render_ns\":" + std::to_string(tstate.render_ns.exchange(0, std::memory_order_relaxed)) +
                ",\"render_calls\":" + std::to_string(tstate.render_calls.exchange(0, std::memory_order_relaxed)) +
                ",\"render_hidden_ns\":" + std::to_string(tstate.render_hidden_ns.exchange(0, std::memory_order_relaxed)) +
                ",\"render_hidden_calls\":" + std::to_string(tstate.render_hidden_calls.exchange(0, std::memory_order_relaxed)) +
                ",\"skipped_display_lists\":" + std::to_string(skipped_lists - tstate.skipped_lists) +
                ",\"skipped_screen_updates\":" + std::to_string(skipped_screens - tstate.skipped_screens) +
                ",\"frontier_hook_ns\":" + std::to_string(hook_ns) + ",\"observer_ns\":" + std::to_string(observer_ns) + "}");
        } catch (...) {}
        tstate.skipped_lists = skipped_lists;
        tstate.skipped_screens = skipped_screens;
    }
    tstate.frames = 0;
    tstate.hidden_frames = 0;
    tstate.first_admit_ns = 0;
    tstate.request_ns.store(0, std::memory_order_release);
}
}
namespace timing {
void open(const std::filesystem::path& path, bool lean, bool trace, bool verify_extent) {
    if (tstate.file) throw std::runtime_error("checkpoint timing already open");
#ifdef _WIN32
    tstate.file = _wfopen(path.c_str(), L"wbx");
#else
    tstate.file = std::fopen(path.c_str(), "wbx");
#endif
    if (!tstate.file) throw std::runtime_error("checkpoint timing exclusive creation failed: " + path.string());
    tstate.lines = 0;
    const std::string header = std::string("{\"type\":\"header\",\"format\":\"sk2-checkpoint-timing\",\"version\":2,"
        "\"clock\":\"steady_clock_ns\",\"lean\":") + (lean ? "true" : "false") + ",\"trace\":" + (trace ? "true" : "false") +
        ",\"verify_extent\":" + (verify_extent ? "true" : "false") + "}\n";
    if (std::fwrite(header.data(), 1, header.size(), tstate.file) != header.size() || std::fflush(tstate.file) != 0) {
        std::fclose(tstate.file);
        tstate.file = nullptr;
        throw std::runtime_error("cannot write checkpoint timing header");
    }
    tstate.on.store(true, std::memory_order_release);
}
void close() noexcept {
    if (!tstate.file) return;
    tstate.on.store(false, std::memory_order_release);
    std::lock_guard guard(tstate.lock);
    const auto footer = "{\"type\":\"end\",\"lines\":" + std::to_string(tstate.lines) + "}\n";
    const bool ok = std::fwrite(footer.data(), 1, footer.size(), tstate.file) == footer.size();
    if (std::fclose(tstate.file) != 0 || !ok) std::fprintf(stderr, "SK2 checkpoint timing: could not finish the file\n");
    tstate.file = nullptr;
}
bool enabled() noexcept { return tstate.on.load(std::memory_order_acquire); }
std::uint64_t now() noexcept { return enabled() ? steady_ns() : 0; }
void write(const std::string& line) {
    if (!enabled()) return;
    std::lock_guard guard(tstate.lock);
    if (!tstate.file) return;
    const auto start = steady_ns();
    std::fwrite(line.data(), 1, line.size(), tstate.file);
    std::fputc('\n', tstate.file);
    std::fflush(tstate.file);
    ++tstate.lines;
    tstate.write_ns.fetch_add(steady_ns() - start, std::memory_order_relaxed);
}
std::uint64_t write_ns() noexcept { return tstate.write_ns.load(std::memory_order_relaxed); }
void render(std::uint64_t ns, bool hidden_work) noexcept {
    if (hidden_work) {
        tstate.render_hidden_ns.fetch_add(ns, std::memory_order_relaxed);
        tstate.render_hidden_calls.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    tstate.render_ns.fetch_add(ns, std::memory_order_relaxed);
    tstate.render_calls.fetch_add(1, std::memory_order_relaxed);
}
}
namespace renderer_time {
namespace {
std::atomic<std::uint64_t> display_list_max{0}, present_max{0};
void note(std::atomic<std::uint64_t>& longest, std::uint64_t ns) noexcept {
    std::uint64_t seen = longest.load(std::memory_order_relaxed);
    while (ns > seen && !longest.compare_exchange_weak(seen, ns, std::memory_order_relaxed)) {}
}
}
void note_display_list(std::uint64_t ns) noexcept { note(display_list_max, ns); }
void note_present(std::uint64_t ns) noexcept { note(present_max, ns); }
std::uint64_t take_display_list_max_ns() noexcept { return display_list_max.exchange(0, std::memory_order_relaxed); }
std::uint64_t take_present_max_ns() noexcept { return present_max.exchange(0, std::memory_order_relaxed); }
}
void input_boundary(RDRAM_ARG1) {
    if (!enabled()) return;
    boundary_seen.store(true, std::memory_order_release);
    while (!continuous.load(std::memory_order_acquire)) {
        auto remaining = permits.load(std::memory_order_acquire);
        if (remaining && permits.compare_exchange_weak(remaining, remaining - 1)) break;
        // A runtime-owned admission wait, not osStopThread. The idle coordinator
        // is the sole waker and uses the ordinary runnable queue and semaphores.
        admission_waiter = this_thread();
        site_audit_park(PASS_RDRAM ParkKind::admission, NULLPTR, 0);
        if (take_restored_park(false)) restored_park_ack(PASS_RDRAM1); // Rewound thread: the blocked state is already restored.
        else run_next_thread_and_wait(PASS_RDRAM1);
        site_audit_unpark(PASS_RDRAM1);
        if (exited.load()) throw thread_terminated{};
    }
    site_audit_stamp(PASS_RDRAM 0, false); // This admission site is spent.
    settled.store(false, std::memory_order_release);
    admitted.fetch_add(1, std::memory_order_release);
    const bool hidden_frame = hidden::active();
    if (hidden_frame) hidden_totals.frames.fetch_add(1, std::memory_order_relaxed);
    if (timing::enabled()) note_admission(hidden_frame);
}
void poll_receive(RDRAM_ARG1) {
    if (!enabled()) return;
    // Retirement publishes ingress before releasing outstanding. Acquire that
    // handoff first: every issued completion is still represented by one of
    // these predicates, independent of which host producer has finished.
    if (tasks_pending() == 0 && !ingress_pending()) return;
    const auto thread = this_thread();
    auto* context = TO_PTR(OSThread, thread)->context;
    bool parked = false;
    {
        std::lock_guard lock(context_mutex);
        for (auto& waiter : poll_waiters) if (!waiter.context) {
            waiter = {thread, context};
            context->frame_step_poll_waiting.store(true, std::memory_order_release);
            polling.fetch_add(1, std::memory_order_release);
            parked = true;
            break;
        }
    }
    if (!parked) fail("frame-step poll continuation capacity exceeded");
    settled.store(false, std::memory_order_release);
    // Not a guest queue receive or osStopThread: retain this continuation and
    // let every other runnable guest reach idle before sealing real ingress.
    run_next_thread_and_wait(PASS_RDRAM1);
    if (exited.load()) throw thread_terminated{};
}
void frame_complete() {
    if (!enabled()) return;
    if (completed.load() >= admitted.load()) fail("unadmitted main frame completed");
    completed.fetch_add(1, std::memory_order_release);
    if (timing::enabled()) note_frame_complete(completed.load(std::memory_order_relaxed));
}
namespace {
// Parked-site audit. At the settle point no guest runs, so RDRAM and every park record are quiescent.
bool chain_contains(RDRAM_ARG PTR(PTR(OSThread)) head, PTR(OSThread) thread) noexcept {
    auto cursor = *TO_PTR(PTR(OSThread), head);
    for (std::size_t steps = 0; cursor != NULLPTR && steps < contexts.size(); ++steps) {
        if (cursor == thread) return true;
        cursor = TO_PTR(OSThread, cursor)->next;
    }
    return false;
}
ParkedGuest describe(RDRAM_ARG const UltraThreadContext& context, bool running) noexcept {
    const auto& park = context.park;
    ParkedGuest guest;
    guest.thread = park.thread;
    if (park.thread == NULLPTR) return guest; // Unreachable for osCreateThread contexts; never dereference NULL.
    guest.id = TO_PTR(OSThread, park.thread)->id;
    if (running) {
        guest.kind = ParkKind::running;
        return guest;
    }
    guest.kind = park.kind;
    guest.queue = park.queue;
    guest.arg5 = park.arg5;
    guest.arg6 = park.arg6;
    guest.site = park.site;
    guest.deep = park.deep;
    if (park.kind == ParkKind::admission) {
        guest.check = admission_waiter == park.thread ? ParkCheck::confirmed : ParkCheck::contradicted;
    } else if (park.kind != ParkKind::unknown) {
        const PTR(PTR(OSThread)) head = static_cast<PTR(PTR(OSThread))>(park.kind == ParkKind::recv ?
            GET_MEMBER(OSMesgQueue, park.queue, blocked_on_recv) : GET_MEMBER(OSMesgQueue, park.queue, blocked_on_send));
        guest.check = TO_PTR(OSThread, park.thread)->queue == head && chain_contains(PASS_RDRAM head, park.thread) ?
            ParkCheck::confirmed : ParkCheck::contradicted;
    }
    return guest;
}
void observe_settle(RDRAM_ARG1) {
    static std::array<ParkedGuest, 512> guests; // idle-only scratch: no allocation
    const std::size_t count = parked_guests(PASS_RDRAM guests.data(), guests.size());
    SettleSample sample;
    sample.admitted = admitted.load(std::memory_order_acquire);
    sample.completed = completed.load(std::memory_order_acquire);
    sample.logical_vis = vis.load(std::memory_order_acquire);
    sample.logical_ticks = clock_ticks.load(std::memory_order_acquire);
    sample.run_queue_empty = thread_queue_empty(PASS_RDRAM running_queue);
    sample.ingress_empty = !ingress_pending();
    sample.polling_zero = polling.load(std::memory_order_acquire) == 0;
    sample.tasks_pending_zero = outstanding.load(std::memory_order_acquire) == 0;
    sample.guests = guests.data();
    sample.count = count;
    settle_observer(PASS_RDRAM sample);
}
}
std::size_t parked_guests(RDRAM_ARG ParkedGuest* out, std::size_t capacity) {
    const auto thread = this_thread();
    const UltraThreadContext* idle_context = thread == NULLPTR ? nullptr : TO_PTR(OSThread, thread)->context;
    std::size_t count = 0;
    {
        std::lock_guard lock(context_mutex);
        for (auto* context : contexts) if (context && count < capacity) out[count++] = describe(PASS_RDRAM *context, context == idle_context);
    }
    std::sort(out, out + count, [](const ParkedGuest& a, const ParkedGuest& b) {
        return a.id != b.id ? a.id < b.id : a.thread < b.thread;
    });
    return count;
}
void idle(RDRAM_ARG1) {
    coordinator_started.store(true, std::memory_order_release);
    if (!thread_queue_empty(PASS_RDRAM running_queue)) return;
    // This is the idle continuation, NOT a game input hook: every other guest
    // is blocked and no runnable guest is hidden behind this native wait.
    // Native readers can retire without further guest execution. No RAM is
    // accessed while the coordinator is waiting for host work or commands.
    for (;;) {
        presentation_allowed.store(false, std::memory_order_seq_cst);
        if (presentation_readers.load(std::memory_order_seq_cst)) {
            std::unique_lock lock(wait_mutex);
            changed.wait_for(lock, std::chrono::milliseconds(10));
            continue;
        }
        if (exited.load() || stopped.load()) throw thread_terminated{};
        const auto serial = wake_serial.load(std::memory_order_acquire);
        if (tasks_pending() == 0) {
            if (drain_ingress(PASS_RDRAM1)) return;
            if (polling.load(std::memory_order_acquire) != 0) {
                // A drain's awakened guests run to their own blocking points
                // first. Only then restore pollers, using current priorities
                // and the exact retained context rather than a recycled ID.
                {
                    std::lock_guard lock(context_mutex);
                    for (auto& waiter : poll_waiters) if (waiter.context) {
                        auto* thread = TO_PTR(OSThread, waiter.thread);
                        waiter.context->frame_step_poll_waiting.store(false, std::memory_order_release);
                        if (thread->context == waiter.context)
                            schedule_running_thread(PASS_RDRAM waiter.thread);
                        waiter = {};
                        polling.fetch_sub(1, std::memory_order_release);
                    }
                }
                if (!thread_queue_empty(PASS_RDRAM running_queue)) return;
            }
            if ((finish_requested.load() || quit_deferred.load()) && !ingress_pending()) { quit(); throw thread_terminated{}; }
            const bool progress = !boundary_seen.load() || continuous.load() || permits.load() ||
                admitted.load() != completed.load();
            if (admission_waiter && (continuous.load() || permits.load())) {
                const auto waiter = admission_waiter;
                admission_waiter = NULLPTR;
                settled.store(false, std::memory_order_release);
                schedule_running_thread(PASS_RDRAM waiter);
                return;
            }
            if (progress) {
                settled.store(false, std::memory_order_release);
                const auto next_vi = vis.fetch_add(1, std::memory_order_relaxed) + 1;
                // 46.875 MHz counter / exactly 60 Hz. No host elapsed time.
                const auto now = next_vi * 781250;
                clock_ticks.store(now, std::memory_order_release);
                if (!vi_callback || !timer_callback) fail("frame-step ingress callbacks not initialized");
                timer_callback(PASS_RDRAM now);
                vi_callback();
                // A logical screen update is a real memory reader too. Do not
                // deliver this VI until its read has retired.
                if (tasks_pending() == 0 && drain_ingress(PASS_RDRAM1)) return;
                continue;
            }
            if (ingress_pending()) {
                // A successful insertion wakes its blocked receiver and
                // returns above. With every guest blocked and no reader left,
                // a remaining retry has no legal paused-frontier consumer.
                // Never invent VI/AI ticks just to flush an unserviced queue.
                if (continuous.load() || permits.load() || admitted.load() != completed.load()) continue;
                fail("frame-step completion retry cannot retire at the paused frontier");
            }
            if (const auto operation = pending_op.exchange(0)) {
                // Checkpoint/restore: the same quiescent point the settle observer uses. The handler owns the baton
                // protocol; a refusal returns normally, a failure after mutation throws (fail()).
                operation_handler(PASS_RDRAM operation);
            }
            if (!settled.load(std::memory_order_acquire)) {
                const auto at = timing::now();
                if (settle_observer) observe_settle(PASS_RDRAM1);
                const auto observed = timing::now();
                if (frontier_hook) frontier_hook(PASS_RDRAM1);
                if (at) note_settle(at, observed - at, timing::now() - observed, completed.load(std::memory_order_relaxed));
            }
            if (session_hook) {
                // The rollback session decides here, at the settled frontier, on the idle guest: it may run the ring's
                // save/restore synchronously, grant one frame (proceed) or ask to be woken at a deadline (wait). `publish`
                // falls through to the paused tail below (paused, halted, done, or no session yet).
                const auto result = session_hook(PASS_RDRAM1);
                if (result.action == session::Action::proceed) {
                    settled.store(false, std::memory_order_release);
                    continue;
                }
                if (result.action == session::Action::wait) {
                    std::unique_lock lock(wait_mutex);
                    changed.wait_for(lock, std::chrono::nanoseconds(result.wait_ns), [&] {
                        return wake_serial.load(std::memory_order_acquire) != serial || exited.load() || stopped.load();
                    });
                    continue;
                }
            }
            settled.store(true, std::memory_order_release);
            presentation_allowed.store(true, std::memory_order_seq_cst);
        }
        std::unique_lock lock(wait_mutex);
        changed.wait_for(lock, std::chrono::milliseconds(10), [&] {
            return wake_serial.load(std::memory_order_acquire) != serial || exited.load() || stopped.load();
        });
    }
}
namespace hidden {
void configure(bool render_to_ram_disabled) noexcept { render_to_ram_off.store(render_to_ram_disabled, std::memory_order_release); }
bool render_to_ram_disabled() noexcept { return render_to_ram_off.load(std::memory_order_acquire); }
bool active() noexcept {
    return completed.load(std::memory_order_acquire) < hidden_until.load(std::memory_order_acquire);
}
bool skip_display_list(bool renderer_writes_guest_memory) noexcept {
    if (renderer_writes_guest_memory) { // fail closed: a list that may write guest RAM is always drawn
        hidden_totals.anyway.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    hidden_totals.skipped.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void screen_update_skipped() noexcept { hidden_totals.screens.fetch_add(1, std::memory_order_relaxed); }
bool muted() noexcept {
    return enabled() && completed.load(std::memory_order_acquire) < audio_muted_until.load(std::memory_order_acquire);
}
bool mute_audio() noexcept {
    if (!muted()) return false;
    hidden_totals.audio.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void renderer_writes(std::uint64_t calls, std::uint64_t bytes) {
    hidden_totals.write_calls.store(calls, std::memory_order_relaxed);
    hidden_totals.write_bytes.store(bytes, std::memory_order_relaxed);
    if (calls && render_to_ram_off.load(std::memory_order_acquire))
        fail("renderer wrote guest memory although render-to-RAM is disabled in frame-step mode");
}
Counters counters() noexcept {
    Counters result;
    result.frames = hidden_totals.frames.load(std::memory_order_relaxed);
    result.display_lists_skipped = hidden_totals.skipped.load(std::memory_order_relaxed);
    result.display_lists_rendered_anyway = hidden_totals.anyway.load(std::memory_order_relaxed);
    result.screen_updates_skipped = hidden_totals.screens.load(std::memory_order_relaxed);
    result.audio_buffers_muted = hidden_totals.audio.load(std::memory_order_relaxed);
    result.renderer_write_calls = hidden_totals.write_calls.load(std::memory_order_relaxed);
    result.renderer_write_bytes = hidden_totals.write_bytes.load(std::memory_order_relaxed);
    const auto until = hidden_until.load(std::memory_order_acquire), done = completed.load(std::memory_order_acquire);
    result.pending = until > done ? until - done : 0;
    return result;
}
}
}
