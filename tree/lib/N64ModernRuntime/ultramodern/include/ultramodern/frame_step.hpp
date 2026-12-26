#pragma once

#include <atomic>
#include <cstdint>
#include <array>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>
#include "ultramodern/ultra64.h"
struct UltraThreadContext;

namespace ultramodern::frame_step {
// idle-frontier-v1: park input/poll continuations, retire native readers,
// deliver request-ordered ingress, then advance one virtual VI if admitted.
struct Status {
    bool enabled = false, booting = true, running = false, paused = false, stopped = false;
    std::uint64_t admitted = 0, completed = 0, pending = 0, logical_vis = 0, logical_ticks = 0;
    const char* error = "";
};
// Opt-in parked-site audit (SK2_SITE_AUDIT_LOG). Diagnostic evidence only: it reads state at the settle point and
// never changes scheduling, ingress, guest memory or registers.
enum class ParkKind : std::uint8_t { unknown, recv, send, jam, admission, running };
// One per guest context, embedded in UltraThreadContext. Only the owning guest writes it, while it holds the baton;
// only idle reads it, at the settle point. Every baton handoff is a semaphore release/acquire pair.
struct ParkRecord {
    PTR(OSThread) thread = NULLPTR;    // guest OSThread address, set by osCreateThread
    std::uint32_t entry = 0;           // guest thread entry vram, set by osCreateThread (checkpoint whitelist key)
    ParkKind kind = ParkKind::unknown; // unknown: not parked inside an instrumented blocking call
    PTR(OSMesgQueue) queue = NULLPTR;  // queue of the parked recv/send/jam
    std::uint32_t arg5 = 0, arg6 = 0;  // r5/r6 of the parked API call
    std::uint32_t site = 0;            // call-site vram stamped by a us.toml hook for this park (0: none)
    bool deep = false;                 // that hook marks a conditional deep site
    std::uint32_t stamp = 0;           // latest hook stamp, matched to its call by the thread's os_ordinal
    bool stamp_deep = false;
    std::uint64_t stamp_ordinal = 0;
};
// Independent corroboration of a park record: the thread is linked into the RDRAM blocked chain of its recorded
// queue (recv/send/jam), or it is the native admission waiter.
enum class ParkCheck : std::uint8_t { none, confirmed, contradicted };
struct ParkedGuest {
    PTR(OSThread) thread = NULLPTR;
    std::int32_t id = 0;
    ParkKind kind = ParkKind::unknown; // running: the idle guest that built the sample
    ParkCheck check = ParkCheck::none;
    PTR(OSMesgQueue) queue = NULLPTR;
    std::uint32_t arg5 = 0, arg6 = 0, site = 0;
    bool deep = false;
};
struct SettleSample {
    std::uint64_t admitted = 0, completed = 0, logical_vis = 0, logical_ticks = 0;
    bool run_queue_empty = false, ingress_empty = false, polling_zero = false, tasks_pending_zero = false;
    const ParkedGuest* guests = nullptr; // every registered guest context, ordered by guest id
    std::size_t count = 0;
};
using SettleObserver = void (*)(RDRAM_ARG const SettleSample&);
bool begin_boot();
void cancel_boot() noexcept;
void enable(bool replay_inputs = false); // Before runtime threads start; one session only.
bool enabled() noexcept;
bool replay_inputs() noexcept;
std::uint64_t queue_generation(std::uint32_t address);
void initialize_ingress() noexcept; // Enable-time only, before any producer.
void enqueue_registered(PTR(OSMesgQueue) queue, OSMesg message, int source,
                        std::uint64_t registration, std::uint64_t queue_lifetime);
void retain_thread(UltraThreadContext* context);
void release_thread(UltraThreadContext* context) noexcept;
bool threads_pending() noexcept;
void wake_threads() noexcept;
std::array<UltraThreadContext*, 512> thread_contexts() noexcept;
struct Failure : std::exception {
    const char* what() const noexcept override { return "frame-step runtime failure"; }
};
// `hidden` of the `count` frames are hidden presentation (see namespace hidden); false when the request is invalid.
bool request_steps(std::uint64_t count, std::uint64_t hidden = 0) noexcept;
void set_callbacks(void (*vi)(), void (*timers)(RDRAM_ARG std::uint64_t));
void request_pause() noexcept;
void request_continue() noexcept;
Status status() noexcept;
void finish_after_drain() noexcept;
// A quit asked for from outside the guest threads (the UI, the control file, the host's quit prompt). The idle coordinator is the only thread that saves
// and restores checkpoints, and it reads every parked guest thread's context while it does: unwinding those threads under it is a use-after-free. So when
// the coordinator has started, it performs the quit itself at its next quiescent point (every guest blocked, no hook running, the way a finished
// session ends) and this returns true; false means the caller must quit now (frame stepping off, the coordinator not started, or the caller is a guest
// thread, which is the coordinator's own situation or a thread that is about to unwind anyway). The caller should still force the quit if it has not
// happened after a few seconds (a guest that never blocks).
bool defer_quit() noexcept;
void reader_started() noexcept;
bool begin_presentation() noexcept;
void end_presentation() noexcept;
void stop() noexcept;
void wake() noexcept;
[[noreturn]] void fail(const char* reason);
void input_boundary(RDRAM_ARG1);
// Failed nonblocking receive: yield only for already issued work/ingress.
// The receive still returns false; this never admits a frame or advances time.
void poll_receive(RDRAM_ARG1);
void frame_complete();
// Called only by the runtime's idle continuation, with no runnable guest.
void idle(RDRAM_ARG1);
std::uint64_t ticks() noexcept;
std::uint64_t task_submitted() noexcept;
void task_retired() noexcept;
std::uint64_t tasks_pending() noexcept;

// Implemented by existing runtime subsystems; all execute on idle's baton.
bool drain_ingress(RDRAM_ARG1);
bool ingress_pending() noexcept;
void advance_vi();
void advance_timers(RDRAM_ARG std::uint64_t now);

// Parked-site audit. The observer runs on the idle guest, holding the baton with every other guest parked, once per
// settle edge immediately before `paused` is published. Install after enable() and before runtime threads start;
// nullptr removes it. All other calls below are no-ops unless an observer is installed.
void set_settle_observer(SettleObserver observer);
bool site_audit_enabled() noexcept;
// A us.toml hook ahead of a jal: the calling guest's next blocking OS message call, or admission wait with no OS
// call in between, is at call site `site`. Site 0 clears the stamp.
void site_audit_stamp(RDRAM_ARG std::uint32_t site, bool deep) noexcept;
// The calling guest is about to block (arg5 is r5 of the API call; the blocking flag is always OS_MESG_BLOCK) / has resumed.
void site_audit_park(RDRAM_ARG ParkKind kind, PTR(OSMesgQueue) queue, std::uint32_t arg5) noexcept;
void site_audit_unpark(RDRAM_ARG1) noexcept;

// Checkpoint support (see ultramodern/checkpoint.hpp). Everything below is inert unless checkpointing is enabled.
// Park records are maintained when either the site audit or checkpointing is enabled.
void set_park_tracking(bool enabled) noexcept;
struct CounterState {
    std::uint64_t admitted = 0, completed = 0, logical_vis = 0, logical_ticks = 0, task_serial = 0;
    PTR(OSThread) admission_waiter = NULLPTR;
};
CounterState counters_get() noexcept;
void counters_set(const CounterState& state) noexcept; // Also clears permits and continuous: only valid at a frontier.
// The restores so far (counters_set calls) and the frontier the last one went back to; {0, 0} before the first. A frame
// that is simulated again after a restore repeats its `completed` under a higher count (the audio trace records both).
struct RestoreMark {
    std::uint64_t count = 0, completed = 0;
};
RestoreMark restore_mark() noexcept;
struct QuiescenceView {
    std::uint64_t permits = 0, outstanding = 0;
    std::uint32_t polling = 0;
    bool continuous = false, boundary_seen = false, finish_requested = false, stopped = false, ingress_pending = false;
};
QuiescenceView quiescence() noexcept;
// The same per-context data as the settle sample, ordered by guest id; returns the count (<= capacity).
std::size_t parked_guests(RDRAM_ARG ParkedGuest* out, std::size_t capacity);
// Message numbering state for the checkpoint `message_queues` domain (mesgqueue.cpp): the queue lifetime and thread
// generation registries, the canonical VI/AI/timer request counters and every producer's MessageCounters (each native
// role's, and each guest context's). Idle only, at a paused frontier. restore returns false for a malformed blob
// (nothing changed) or when a guest of the blob has no registered context (state already applied: fatal for the caller).
void message_state_save(std::vector<std::uint8_t>& blob);
bool message_state_restore(const std::vector<std::uint8_t>& blob);

constexpr std::uint8_t operation_checkpoint = 1, operation_restore = 2, operation_verify = 3;
using OperationHandler = void (*)(RDRAM_ARG std::uint8_t operation);
using FrontierHook = void (*)(RDRAM_ARG1);
// Both run on the idle guest at the settled frontier (see idle()). Install before runtime threads start.
void set_operation_handler(OperationHandler handler) noexcept;
void set_frontier_hook(FrontierHook hook) noexcept;
// Request one operation; false unless paused, a handler is installed and no other operation is pending.
bool request_checkpoint() noexcept;
bool request_restore(bool verify_only) noexcept;

struct CheckpointStatus {
    bool present = false;
    std::uint64_t completed = 0, logical_vis = 0, rdram_hash = 0;
    std::uint64_t saves = 0, restores = 0, operations = 0;
    std::string last = "none"; // none|saved|restored|verified|refused|failed
    std::string error;
    std::vector<std::string> diff; // verify-only: domains (and "rdram") that differ from the checkpoint
};
CheckpointStatus checkpoint_status();
void set_checkpoint_status(const CheckpointStatus& status);

// Rewind (restore) plumbing. begin_resume is called by _thread_func before it re-enters a rewound thread's entry
// function; the entry's dispatch calls take_resume_site, which returns the parked call site (0: normal start) and arms
// the "restored park" of that thread's next blocking call.
void begin_resume(std::uint32_t site) noexcept;
bool resuming() noexcept;
std::uint32_t take_resume_site() noexcept;
// Blocking loops only: true exactly once for the call that follows take_resume_site. The RDRAM blocked chain already
// contains the thread, so the caller must not insert it, and parks through restored_park_ack.
bool take_restored_park(bool message_call) noexcept;
void set_restore_idle(PTR(OSThread) idle) noexcept;
void restored_park_ack(RDRAM_ARG1);

// Measurement only (SK2_CHECKPOINT_TIMING): a JSONL file of monotonic host nanoseconds. Nothing reads it back, so it can
// affect neither state nor digests; with no file open `enabled()` is false and `now()` is 0 (no clock is read).
namespace timing {
void open(const std::filesystem::path& path, bool lean, bool trace, bool verify_extent); // exclusive create; throws
void close() noexcept;                       // writes the footer; after every guest has been joined
bool enabled() noexcept;
std::uint64_t now() noexcept;                // steady_clock ns, 0 when disabled
void write(const std::string& line);         // one complete JSON object without newline; thread safe
void render(std::uint64_t ns, bool hidden_work = false) noexcept; // time inside a canonical renderer call (gfx thread)
std::uint64_t write_ns() noexcept;           // total time spent inside write() so far (the file's own I/O); 0 when never opened
}

// How long the renderer took, for whoever logs what a frame cost (always on; the gfx thread notes, a reader takes the longest
// since its last take). A display list is what the guest waits for; a presentation is what the next display list waits behind.
namespace renderer_time {
void note_display_list(std::uint64_t ns) noexcept;
void note_present(std::uint64_t ns) noexcept;
std::uint64_t take_display_list_max_ns() noexcept;
std::uint64_t take_present_max_ns() noexcept;
}

// Hidden frames (frame-step mode only): the controller marks the first M frames of a `step N` batch as hidden. A frame's
// OUTPUT is hidden, never its simulation: every guest-visible effect (SP/DP completions and their order, registrations and
// serials, VI/AI ticks, the logical audio accounting, RSP audio tasks) happens exactly as in a visible frame. Hidden: the
// display list is not handed to the renderer, the canonical screen update is not presented, and the audio buffer is not
// queued to the host device. Which frame a piece of output belongs to is decided where it is produced, on a thread that
// holds the guest baton, as `completed < until`: output produced while frame number `completed + 1` is the one in
// progress or next to be admitted belongs to that frame. Idle only ticks the VI while a permit or an unfinished frame
// exists, so the display list built by frame n is submitted (and hidden or shown) in frame n+1's window, before n+1 is
// admitted: a batch of N frames from frontier c shows/hides the lists built by frames c .. c+N-1, and the list of the
// batch's own last frame waits for the next batch. The decision travels with the queued action, so a task still in flight
// when the batch ends keeps the mode it was submitted with.
//
// Video and audio are decided separately. A `step N` batch hides and mutes the same frames. A rollback session hides every
// frame of a tick but the last, and mutes only the frames it simulates AGAIN after a restore: their sound was heard when
// they were simulated the first time. A catch-up frame (simulated for the first time, but not shown) is hidden and heard,
// so that every frame's audio reaches the device exactly once and the device queue gets what it needs after a late tick.
//
// Renderer writes into guest RAM. RT64's render-to-RAM path would write the framebuffers into RDRAM (rt64_state.cpp:1481,
// :1484), which would make RDRAM depend on the host GPU and on which frames were hidden. Frame-step mode therefore turns
// it off for the whole session (`configure`), for visible and hidden frames alike, and `renderer_writes` is a tripwire:
// any renderer write into guest RAM while it is off fails the run.
namespace hidden {
struct Counters {
    std::uint64_t frames = 0;               // admitted frames that were hidden
    std::uint64_t display_lists_skipped = 0;
    std::uint64_t display_lists_rendered_anyway = 0; // hidden, but the renderer can write guest memory: drawn, never skipped
    std::uint64_t screen_updates_skipped = 0;
    std::uint64_t audio_buffers_muted = 0;
    std::uint64_t renderer_write_calls = 0, renderer_write_bytes = 0; // cumulative renderer writes into guest RAM
    std::uint64_t pending = 0;              // hidden frames still to be admitted in the accepted batch
};
void configure(bool render_to_ram_disabled) noexcept; // before runtime threads start; default: disabled in step mode
bool render_to_ram_disabled() noexcept;
bool active() noexcept;                         // work produced now is hidden output (video)
// Output produced now belongs to a frame whose audio is muted. In a rollback session that is a re-simulated frame: every
// one-shot host output of it (audio, rumble) was already given to the host at its first simulation. Not counted.
bool muted() noexcept;
// Gfx thread. A hidden display list is skipped only when the renderer cannot write guest memory; otherwise it is drawn
// anyway and counted. Returns true to skip the renderer call.
bool skip_display_list(bool renderer_writes_guest_memory) noexcept;
void screen_update_skipped() noexcept;
bool mute_audio() noexcept;                     // guest audio thread: muted(), counted: do not queue this buffer to the device
// Gfx thread, after every renderer call: cumulative writes the renderer has made into guest RAM. Fails the run when any
// were made while render-to-RAM is configured off.
void renderer_writes(std::uint64_t calls, std::uint64_t bytes);
Counters counters() noexcept;
}

// Rollback session driver (src/game/rollback_session.cpp). A hook called from idle() on the idle guest at every settled
// frontier, after the frontier hook and before `paused` would be published. Everything it calls (the checkpoint ring,
// step()) is synchronous on that guest; it never waits for another guest. While it keeps answering `proceed`/`wait` the run
// is never published as paused and the presentation gate stays closed; `publish` falls through to the ordinary paused tail.
namespace session {
enum class Action : std::uint8_t {
    publish,  // nothing to do: publish the frontier as paused (and allow presentation)
    proceed,  // a frame was granted with step(): re-evaluate the idle loop
    wait,     // nothing to do for wait_ns: sleep (woken early by wake()/quit) and ask again
};
struct Result {
    Action action = Action::publish;
    std::int64_t wait_ns = 0;
};
using Hook = Result (*)(RDRAM_ARG1);
void set_hook(Hook hook) noexcept; // before runtime threads start; nullptr removes it
// Idle guest only, from the hook: grant exactly one frame (the next admission). `hide_video`: the frame is hidden output
// (not drawn, not presented). `mute_audio`: its audio is not queued to the device. False if a permit is already
// outstanding. Unlike request_steps() it does not require, and never publishes, a paused status.
bool step(bool hide_video, bool mute_audio) noexcept;
bool step(bool hidden) noexcept; // step(hidden, hidden): hidden and muted, or shown and heard
}
}
