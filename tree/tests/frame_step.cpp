#include "sk2_frame_step.hpp"
#include "sk2_input.hpp"
#include "sk2_tape_domain.hpp"
#include "sk2_rollback.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/scheduler_observer.hpp"
#include "ultramodern/checkpoint.hpp"
#include "json/json.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <map>
#include <new>
#include <set>
#include <sstream>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <sys/wait.h>
#endif

// Real queues, priority scheduling, native guest contexts, semaphore handoffs,
// timers, controller service and audio accounting. Only generated guest code
// and the renderer are replaced by the bounded fixture entrypoints below.
std::atomic_bool exited{false};
thread_local bool count_allocations = false;
thread_local unsigned allocations = 0;
thread_local std::size_t largest_allocation = 0;
void* operator new(std::size_t size) {
    if (count_allocations) {
        ++allocations;
        if (size > largest_allocation) largest_allocation = size;
    }
    if (auto* memory = std::malloc(size ? size : 1)) return memory;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {
using namespace ultramodern;
namespace step = ultramodern::frame_step;
using namespace std::chrono_literals;
constexpr s32 main_queue = static_cast<s32>(0x80001000u), main_buffer = static_cast<s32>(0x80001100u);
constexpr s32 completion_queue = static_cast<s32>(0x80001200u), completion_buffer = static_cast<s32>(0x80001300u);
constexpr s32 timer_queue = static_cast<s32>(0x80001400u), timer_buffer = static_cast<s32>(0x80001500u);
constexpr s32 si_queue = static_cast<s32>(0x80001600u), si_buffer = static_cast<s32>(0x80001700u);
constexpr s32 full_vi_queue = static_cast<s32>(0x80001800u), full_vi_buffer = static_cast<s32>(0x80001900u);
constexpr s32 full_ai_queue = static_cast<s32>(0x80001A00u), full_ai_buffer = static_cast<s32>(0x80001B00u);
constexpr s32 idle_thread = static_cast<s32>(0x80002000u), main_thread = static_cast<s32>(0x80002400u);
constexpr s32 timer_first = static_cast<s32>(0x80003000u), timer_second = static_cast<s32>(0x80003100u);
constexpr s32 pads_address = static_cast<s32>(0x80003200u), pfs_address = static_cast<s32>(0x80003400u);
constexpr s32 service_thread = static_cast<s32>(0x80002800u), nested_thread = static_cast<s32>(0x80002C00u);
// Parked-site audit fixture (--site-audit).
constexpr s32 audit_recv_queue = static_cast<s32>(0x80005000u), audit_recv_buffer = static_cast<s32>(0x80005100u);
constexpr s32 audit_send_queue = static_cast<s32>(0x80005200u), audit_send_buffer = static_cast<s32>(0x80005300u);
constexpr s32 audit_plain_queue = static_cast<s32>(0x80005400u), audit_plain_buffer = static_cast<s32>(0x80005500u);
constexpr s32 audit_poll_queue = static_cast<s32>(0x80005600u), audit_poll_buffer = static_cast<s32>(0x80005700u);
constexpr s32 audit_tick_address = static_cast<s32>(0x80005800u), audit_message = static_cast<s32>(0x80005900u);
constexpr s32 audit_threads[3] = {static_cast<s32>(0x80004400u), static_cast<s32>(0x80004800u), static_cast<s32>(0x80004C00u)};
std::uint8_t* memory = nullptr;
std::atomic<std::uint64_t> native_job{0}, native_release{0}, real_reader_finished{0}, completion_lifetime{0};
std::atomic<unsigned> completed_bookkeeping{0}, physical_value{0x1234}, physical_polls{0}, physical_reads{0}, physical_feedback_reads{0};
std::atomic<unsigned> reader_checksum{0};
std::atomic<unsigned> periodic_drops{0};
std::atomic<bool> guest_failed{false};
bool polling_fixture = false;
bool audit_fixture = false;
std::atomic<bool> nested_poll_entered{false}, nested_poll_returned{false}, main_poll_returned{false};
std::array<MessageDelivery, 4096> deliveries{};
std::size_t delivery_count = 0;
void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
template<class Predicate> void until(Predicate predicate, const char* message) {
    const auto deadline = std::chrono::steady_clock::now() + 1500ms;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error(message);
        std::this_thread::sleep_for(1ms);
    }
}
void capture(void*, std::uint8_t*, const MessageDelivery& value) noexcept {
    if (delivery_count == deliveries.size()) std::terminate();
    deliveries[delivery_count++] = value;
    if ((value.queue == static_cast<std::uint32_t>(full_vi_queue) ||
         value.queue == static_cast<std::uint32_t>(full_ai_queue)) &&
        value.outcome == MessageDeliveryOutcome::drop) periodic_drops.fetch_add(1, std::memory_order_relaxed);
}
void fixture_vi() {
    enqueue_external_message_src(main_queue, 5, false, EventMessageSource::Vi);
}
input::connected_device_info_t physical_device(int) {
    throw std::runtime_error("step topology queried physical device state");
}
void poll_input() { physical_polls.fetch_add(1); }
bool get_input(int controller, std::uint16_t* buttons, float* x, float* y) {
    physical_reads.fetch_add(1);
    *buttons = static_cast<std::uint16_t>(physical_value.load()); *x = 0; *y = 0;
    return controller == 0;
}
std::size_t host_audio_depth() { physical_feedback_reads.fetch_add(1); return 1000000; }
void configure_input() {
    input::callbacks_t callbacks{};
    callbacks.get_connected_device_info = physical_device;
    callbacks.poll_input = poll_input;
    callbacks.get_input = get_input;
    input::set_callbacks(callbacks);
    audio_callbacks_t audio{};
    audio.get_frames_remaining = host_audio_depth;
    set_audio_callbacks(audio);
}
void controller_checks(std::uint8_t* rdram, bool replay) {
    osCreateMesgQueue(rdram, si_queue, si_buffer, 8);
    std::uint8_t mask = 0;
    osContInit(rdram, si_queue, &mask, pads_address);
    require(mask == 15, "step mode did not establish fixed four-port topology");
    auto* statuses = TO_PTR(OSContStatus, pads_address);
    for (unsigned index = 0; index < 4; ++index)
        require(statuses[index].err_no == 0 && statuses[index].status == 0, "physical topology/Pak leaked into step profile");
    osContStartReadData(rdram, si_queue);
    physical_value.store(0x4321);
    std::array<OSContPad, 4> pads{};
    osContGetReadData(pads.data());
    require(pads[0].button == (replay ? 0 : 0x1234), "controller value was not latched at logical SI request");
    for (unsigned index = 1; index < 4; ++index)
        require(pads[index].button == 0 && pads[index].err_no == 0, "absent physical controller changed canonical error state");
    require(osMotorInit(rdram, si_queue, pfs_address, 0) == 1, "virtual no-Pak query depended on physical rumble device");
    if (replay) require(physical_reads.load() == 0, "replay service sampled physical values before tape override");
}
void launch_reader(std::uint64_t id) {
    require(step::task_submitted() == id, "task submission serial is not guest-logical");
    native_job.store(id, std::memory_order_release);
    native_job.notify_all();
}
void polling_service_guest(std::uint8_t* rdram) {
    const auto message = static_cast<s32>(0x80003600u);
    for (;;) {
        osRecvMesg(rdram, full_vi_queue, message, OS_MESG_BLOCK);
        if (*TO_PTR(OSMesg, message) == 1) {
            osContStartReadData(rdram, si_queue);
            osRecvMesg(rdram, si_queue, NULLPTR, OS_MESG_BLOCK);
        } else {
            osSendMesg(rdram, timer_queue, 1, OS_MESG_BLOCK);
        }
    }
}
void nested_poll_guest(std::uint8_t* rdram) {
    osRecvMesg(rdram, full_ai_queue, NULLPTR, OS_MESG_BLOCK);
    nested_poll_entered.store(true, std::memory_order_release);
    require(osRecvMesg(rdram, timer_queue, NULLPTR, OS_MESG_NOBLOCK) == -1,
        "nested failed poll changed its original receive result");
    nested_poll_returned.store(true, std::memory_order_release);
    osSendMesg(rdram, timer_queue, 1, OS_MESG_BLOCK);
    osRecvMesg(rdram, full_ai_queue, NULLPTR, OS_MESG_BLOCK);
}
void polling_main_guest(std::uint8_t* rdram) {
    osCreateMesgQueue(rdram, main_queue, main_buffer, 1);
    osCreateMesgQueue(rdram, completion_queue, completion_buffer, 1);
    osCreateMesgQueue(rdram, timer_queue, timer_buffer, 1);
    osCreateMesgQueue(rdram, si_queue, si_buffer, 1);
    osCreateMesgQueue(rdram, full_vi_queue, full_vi_buffer, 2);
    osCreateMesgQueue(rdram, full_ai_queue, full_ai_buffer, 1);
    osCreateThread(rdram, service_thread, 6, 3, 0, 0x8000D000, 3);
    osStartThread(rdram, service_thread);
    osCreateThread(rdram, nested_thread, 7, 4, 0, 0x8000C000, 1);
    osStartThread(rdram, nested_thread);
    step::input_boundary(rdram);
    const auto clock = step::ticks();
    for (unsigned index = 0; index < 16; ++index)
        require(osRecvMesg(rdram, completion_queue, NULLPTR, OS_MESG_NOBLOCK) == -1,
            "empty no-work receive did not return promptly");
    require(step::ticks() == clock && step::tasks_pending() == 0 && !step::ingress_pending(),
        "empty nonblocking poll invented canonical work or time");

    // Actual save-screen dependency: the higher-priority controller service
    // blocks on staged SI, while main queues a probe and polls its reply.
    osSendMesg(rdram, full_vi_queue, 1, OS_MESG_BLOCK);
    osSendMesg(rdram, full_vi_queue, 2, OS_MESG_BLOCK);
    require(osRecvMesg(rdram, timer_queue, NULLPTR, OS_MESG_NOBLOCK) == -1,
        "failed probe poll did not preserve its original false result");
    require(osRecvMesg(rdram, timer_queue, NULLPTR, OS_MESG_NOBLOCK) == 0,
        "main poll starved the SI-blocked service's real probe reply");
    require(step::ticks() == clock, "SI polling frontier invented a VI/timer tick");

    launch_reader(1);
    osSendMesg(rdram, full_ai_queue, 1, OS_MESG_BLOCK);
    require(osRecvMesg(rdram, completion_queue, NULLPTR, OS_MESG_NOBLOCK) == -1,
        "reader-fenced failed poll changed its original result");
    main_poll_returned.store(true, std::memory_order_release);
    require(real_reader_finished.load(std::memory_order_acquire) == 1 && !nested_poll_returned.load(),
        "poller crossed a native reader or lost its priority");
    const auto message = static_cast<s32>(0x80003700u);
    require(osRecvMesg(rdram, completion_queue, message, OS_MESG_NOBLOCK) == 0 &&
        *TO_PTR(OSMesg, message) == 77, "first native completion missing after poll frontier");
    require(osRecvMesg(rdram, completion_queue, NULLPTR, OS_MESG_NOBLOCK) == -1,
        "retained-retry poll changed its failed receive result");
    require(osRecvMesg(rdram, completion_queue, message, OS_MESG_NOBLOCK) == 0 &&
        *TO_PTR(OSMesg, message) == 78, "poll ignored the retained lossless completion retry");
    osRecvMesg(rdram, timer_queue, NULLPTR, OS_MESG_BLOCK);
    require(nested_poll_returned.load() && step::ticks() == clock,
        "nested poll continuation was lost or invented clock progress");
    step::frame_complete();
    step::input_boundary(rdram);
}

void main_guest(std::uint8_t* rdram) {
    osCreateMesgQueue(rdram, main_queue, main_buffer, 1);
    osCreateMesgQueue(rdram, completion_queue, completion_buffer, 1);
    osCreateMesgQueue(rdram, timer_queue, timer_buffer, 8);
    osCreateMesgQueue(rdram, full_vi_queue, full_vi_buffer, 1);
    osCreateMesgQueue(rdram, full_ai_queue, full_ai_buffer, 1);
    require(osSendMesg(rdram, full_vi_queue, 1, OS_MESG_NOBLOCK) == 0 &&
        osSendMesg(rdram, full_ai_queue, 1, OS_MESG_NOBLOCK) == 0, "cannot fill periodic consumer edge queues");
    enqueue_external_message_src(full_vi_queue, 2, false, EventMessageSource::Vi);
    step::enqueue_registered(full_ai_queue, 2, static_cast<int>(EventMessageSource::Ai), 3,
        step::queue_generation(static_cast<std::uint32_t>(full_ai_queue)));
    completion_lifetime.store(step::queue_generation(static_cast<std::uint32_t>(completion_queue)));
    controller_checks(rdram, false);
    set_audio_frequency(32000);
    queue_audio_buffer(rdram, pads_address, 64000);
    const auto depth = get_remaining_audio_bytes();
    require(get_remaining_audio_bytes() == depth && physical_feedback_reads.load() == 0,
        "host audio feedback/elapsed time changed virtual AI depth");
    osSetTimer(rdram, timer_second, 781250, 0, timer_queue, 20);
    osSetTimer(rdram, timer_first, 781250, 0, timer_queue, 10);
    for (std::uint64_t frame = 1;; ++frame) {
        step::input_boundary(rdram);
        if (frame == 1) {
            launch_reader(1);
            step::frame_complete();
            require(osRecvMesg(rdram, completion_queue, NULLPTR, OS_MESG_BLOCK) == 0, "first real completion missing");
            require(real_reader_finished.load() >= 1, "guest received completion before actual memory reader finished");
            require(osRecvMesg(rdram, completion_queue, NULLPTR, OS_MESG_BLOCK) == 0, "requeued completion was discarded");
            completed_bookkeeping.store(1);
        } else if (frame == 2) {
            launch_reader(2);
            require(osRecvMesg(rdram, completion_queue, NULLPTR, OS_MESG_BLOCK) == 0, "second held task completion missing");
            require(real_reader_finished.load() >= 2, "second completion preceded memory retirement");
            require(osRecvMesg(rdram, completion_queue, NULLPTR, OS_MESG_BLOCK) == 0, "second requeued completion missing");
            step::frame_complete();
            completed_bookkeeping.store(2);
        } else step::frame_complete();
        require(osRecvMesg(rdram, main_queue, NULLPTR, OS_MESG_BLOCK) == 0, "next logical VI missing");
    }
}
// Guests park exactly where the us.toml hooks would label them: the stamps stand in for the generated hook calls.
constexpr unsigned site_main_a = 0x8006DB08, site_main_b = 0x8006DBB0, site_recv = 0x80070A00,
                   site_deep_send = 0x8003B1E0, site_consumed = 0x80070A40;
void audit_recv_guest(std::uint8_t* rdram) {
    for (;;) {
        step::site_audit_stamp(rdram, site_recv, false);
        osRecvMesg(rdram, audit_recv_queue, audit_message, OS_MESG_BLOCK);
    }
}
void audit_send_guest(std::uint8_t* rdram) {
    // The capacity-1 queue is never drained: the second send parks, like an unconsumed controller result.
    for (;;) {
        step::site_audit_stamp(rdram, site_deep_send, true);
        osSendMesg(rdram, audit_send_queue, 8, OS_MESG_BLOCK);
    }
}
void audit_plain_guest(std::uint8_t* rdram) {
    // A stamp spent by a nonblocking call, which never parks, must not label a later unstamped park.
    step::site_audit_stamp(rdram, site_consumed, false);
    require(osRecvMesg(rdram, audit_poll_queue, NULLPTR, OS_MESG_NOBLOCK) == -1, "audit poll queue was not empty");
    for (;;) osRecvMesg(rdram, audit_plain_queue, NULLPTR, OS_MESG_BLOCK);
}
void audit_main_guest(std::uint8_t* rdram) {
    osCreateMesgQueue(rdram, main_queue, main_buffer, 1);
    osCreateMesgQueue(rdram, audit_recv_queue, audit_recv_buffer, 1);
    osCreateMesgQueue(rdram, audit_send_queue, audit_send_buffer, 1);
    osCreateMesgQueue(rdram, audit_plain_queue, audit_plain_buffer, 1);
    osCreateMesgQueue(rdram, audit_poll_queue, audit_poll_buffer, 1);
    for (unsigned index = 0; index < 3; ++index) {
        osCreateThread(rdram, audit_threads[index], 21 + index, 5 + index, 0,
            static_cast<s32>(0x8000B000u - 0x1000u * index), 3);
        osStartThread(rdram, audit_threads[index]);
    }
    for (std::uint32_t frame = 0;; ++frame) {
        step::site_audit_stamp(rdram, site_main_b, false);
        step::input_boundary(rdram);
        step::frame_complete();
        *TO_PTR(std::uint32_t, audit_tick_address) = (frame + 1) << 16;
        step::site_audit_stamp(rdram, site_main_a, false);
        require(osRecvMesg(rdram, main_queue, NULLPTR, OS_MESG_BLOCK) == 0, "next logical VI missing");
    }
}
// ---- Checkpoint fixture (--checkpoint*) -----------------------------------------------------------------------------
// Guests keep loop-carried state in a native context (CkCtx), as generated code keeps it in recomp_context, and write
// values derived from it to RDRAM: a restore that misses a context field, a queue detail or a park changes the outputs.
// Each parked call site has a dispatch label before its stamp, with argument set-up before the label, as Stage 3 emits.
namespace ckpt = ultramodern::checkpoint;
constexpr s32 ck_recv_queue = static_cast<s32>(0x80006000u), ck_recv_buffer = static_cast<s32>(0x80006100u);
constexpr s32 ck_pair_queue = static_cast<s32>(0x80006200u), ck_pair_buffer = static_cast<s32>(0x80006300u);
constexpr s32 ck_send_queue = static_cast<s32>(0x80006400u), ck_send_buffer = static_cast<s32>(0x80006500u);
constexpr s32 ck_late_queue = static_cast<s32>(0x80006600u), ck_late_buffer = static_cast<s32>(0x80006700u);
constexpr s32 ck_msg_recv = static_cast<s32>(0x80006800u), ck_msg_pair = static_cast<s32>(0x80006900u);
constexpr s32 ck_token = static_cast<s32>(0x80006A00u), ck_out = static_cast<s32>(0x80007000u);
constexpr s32 ck_threads[4] = {static_cast<s32>(0x80008000u), static_cast<s32>(0x80008400u),
                               static_cast<s32>(0x80008800u), static_cast<s32>(0x80008C00u)};
constexpr unsigned ck_site_send = 0x80071100, ck_site_pair2 = 0x80070B18;
bool ck_fixture = false;
std::atomic<bool> ck_quit_on_resume{false}, ck_runaway{false}, ck_spawn_late{false}, ck_validate_refuse{false};
std::atomic<bool> ck_refuse_restore{false}; // restore (and its dry run) only: the rollback fixtures' F4 injection
std::atomic<unsigned> ck_test_value{1};
std::vector<std::string> ck_events;
// The Config::frontier / Config::marker calls in order ("frontier|checkpoint|restore:completed:vis"): what sk2's glue turns
// into the version 6 determinism-log boundary records. Must equal the trace's frontier/marker order exactly.
std::vector<std::string> ck_boundary;
// Heap fixture (--checkpoint-heap): a "heap" from ck_heap_start whose written extent is tracked by ck_heap_bound and
// restored by the ck_heap domain, as librecomp's heap_high_water is restored by the "heap" domain. A guest "allocates"
// by writing past the bound and raising it (ck_main_guest, on request).
constexpr std::uint32_t ck_heap_start = 0x80010000u;
bool ck_heap_mode = false;
std::atomic<std::uint32_t> ck_heap_bound{ck_heap_start + 0x100}, ck_heap_request{0};
std::atomic<bool> ck_heap_unaligned{false}, ck_heap_outside{false};

// Counter rewind fixture (--checkpoint-counters): every frame the main guest submits two native tasks, as the runtime does
// for an RSP task and a graphics task, and waits for their three completions. Two native threads with the SP-task and gfx
// identities complete them through the ingress ring, so their request counters are numbered natively, like the runtime's.
bool ck_counters_mode = false;
constexpr s32 ck_done_queue = static_cast<s32>(0x80006B00u), ck_done_buffer = static_cast<s32>(0x80006C00u),
              ck_msg_done = static_cast<s32>(0x80006D00u);
struct CkNativeJob { std::atomic<std::uint64_t> id{0}, sequence{0}; };
std::array<CkNativeJob, 2> ck_native_jobs; // [0] SP-task-like, [1] gfx-like
std::atomic<bool> ck_native_stop{false};
std::vector<std::thread> ck_native_threads;
// What a rewound guest must find in its MessageCounters when it re-enters, derived from the park the checkpoint saw.
struct CkExpected { std::uint64_t request = 0, os_ordinal = 0; };
std::map<s32, CkExpected> ck_expected;
std::map<std::uint64_t, std::map<s32, CkExpected>> ck_expected_by_frame; // per checkpointed frame: ring restores pick any of them

// Override fixture (--checkpoint-override): the main guest exchanges one tape record per frame, as sk2_input_begin does in
// replay, folds the pads it was handed into its context (so the guest state follows the applied input) and writes the fold to
// RDRAM. The ck_tape domain IS the sk2_tape domain's code (include/sk2_tape_domain.hpp): the cursor moves back only through replay_seek,
// and its digest (the cursor alone) is compared between a rollback session and the straight replay of its committed tape.
bool ck_input_mode = false;
bool ck_lean = false;                   // --checkpoint-lean: SK2_CHECKPOINT_LEAN
std::filesystem::path ck_timing_path;   // --checkpoint-timing/--checkpoint-lean: SK2_CHECKPOINT_TIMING
bool ck_tape_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) { return sk2::tape_domain::save(blob); }
bool ck_tape_check(RDRAM_ARG const std::vector<std::uint8_t>& blob, std::string& refusal) { return sk2::tape_domain::check(blob, refusal); }
void ck_tape_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) { sk2::tape_domain::restore(blob); }

struct CkCtx { std::uint64_t acc = 0, counter = 0, arg = 0; };
struct CkLive { s32 thread = 0; CkCtx* live = nullptr; std::vector<std::uint8_t> staged; bool has_staged = false; };
std::array<CkLive, 16> ck_registry;
CkLive* ck_find(s32 thread, bool create) {
    for (auto& entry : ck_registry) if (entry.live && entry.thread == thread) return &entry;
    if (!create) return nullptr;
    for (auto& entry : ck_registry) if (!entry.live) { entry.thread = thread; return &entry; }
    throw std::runtime_error("checkpoint fixture context registry is full");
}
void ck_enter(CkCtx* ctx) { // the thread-create callback: bind the live context; load the snapshot on a rewound entry
    auto* entry = ck_find(this_thread(), true);
    entry->thread = this_thread();
    entry->live = ctx;
    if (step::resuming() && entry->has_staged) {
        entry->has_staged = false;
        ckpt::BlobReader reader(entry->staged);
        require(reader.get(ctx->acc) && reader.get(ctx->counter) && reader.get(ctx->arg) && reader.done(),
            "malformed fixture context snapshot");
    }
}
bool ck_thread_save(PTR(OSThread) thread, std::vector<std::uint8_t>& blob) {
    ckpt::BlobWriter writer(blob);
    if (const auto* entry = ck_find(thread, false)) {
        writer.put(entry->live->acc);
        writer.put(entry->live->counter);
        writer.put(entry->live->arg);
        return true;
    }
    return thread == idle_thread; // the idle guest keeps no context
}
void ck_thread_stage(PTR(OSThread) thread, const std::vector<std::uint8_t>& blob) {
    if (auto* entry = ck_find(thread, false)) { entry->staged = blob; entry->has_staged = true; }
}
// Default: the whole 128 KiB RDRAM. Heap mode: the low 64 KiB plus the heap up to its page-rounded bound.
std::vector<ckpt::Extent> ck_extents(RDRAM_ARG1) {
    if (!ck_heap_mode) return {{0x80000000u, 0x20000u}};
    const std::uint32_t end = (ck_heap_bound.load() + 0xFFFu) & ~0xFFFu;
    std::vector<ckpt::Extent> result{{0x80000000u, 0x10000u}, {ck_heap_start, end - ck_heap_start}};
    if (ck_heap_unaligned.load()) result[1].size += 8;
    if (ck_heap_outside.load()) result[1].size = 0x20000u;
    return result;
}
bool ck_site_allowed(std::uint32_t entry, std::uint32_t site) {
    return (entry == 2 && (site == site_main_b || site == site_main_a)) || (entry == 8 && site == site_recv) ||
           (entry == 9 && site == ck_site_send) || (entry == 10 && (site == site_consumed || site == ck_site_pair2));
}
bool ck_validate(RDRAM_ARG bool restore, std::string& why) {
    if (!restore) { // the same refusal the checkpoint glue returns
        why = sk2::input::override_checkpoint_refusal();
        if (!why.empty()) return false;
    }
    if (restore && ck_refuse_restore.load()) {
        why = "fixture restore precondition";
        return false;
    }
    if (!ck_validate_refuse.load()) return true;
    why = restore ? "fixture restore precondition" : "fixture precondition";
    return false;
}
void ck_marker(RDRAM_ARG const char* event, std::uint64_t completed, std::uint64_t logical_vis) {
    ck_events.push_back(std::string(event) + ":" + std::to_string(completed) + ":" + std::to_string(logical_vis));
    ck_boundary.push_back(std::string(event) + ":" + std::to_string(completed) + ":" + std::to_string(logical_vis));
    if (std::string(event) == "checkpoint") {
        // A guest parked in a call has counted it; the thread re-executes that call, so it must re-enter with the counts
        // from before it: one fewer ordinal for a receive, one fewer ordinal and request for a send. (This is the
        // specification, derived here independently of the runtime's save code.)
        ck_expected.clear();
        for (const auto* context : step::thread_contexts()) {
            if (!context || context->park.thread == NULLPTR || context->park.thread == idle_thread) continue;
            const bool receiving = context->park.kind == step::ParkKind::recv, sending = context->park.kind == step::ParkKind::send;
            ck_expected[context->park.thread] = {context->message_counters.request - (sending ? 1 : 0),
                context->message_counters.os_ordinal - ((receiving || sending) ? 1 : 0)};
        }
        ck_expected_by_frame[completed] = ck_expected;
    } else if (std::string(event) == "restore") { // the marker precedes the thread rewind: the slot's own counters apply
        const auto found = ck_expected_by_frame.find(completed);
        if (found != ck_expected_by_frame.end()) ck_expected = found->second;
    }
    sk2::frame_step::write_site_audit_marker(event, completed, logical_vis); // no-op unless a site audit is active
}
void ck_frontier(RDRAM_ARG std::uint64_t completed, std::uint64_t logical_vis) {
    ck_boundary.push_back("frontier:" + std::to_string(completed) + ":" + std::to_string(logical_vis));
}
bool ck_heap_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) {
    ckpt::BlobWriter writer(blob);
    writer.put(ck_heap_bound.load());
    return true;
}
void ck_heap_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    ckpt::BlobReader reader(blob);
    std::uint32_t bound = 0;
    if (reader.get(bound)) ck_heap_bound.store(bound);
}
bool ck_test_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) {
    ckpt::BlobWriter writer(blob);
    writer.put(ck_test_value.load());
    return true;
}
void ck_test_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    ckpt::BlobReader reader(blob);
    unsigned value = 0;
    if (reader.get(value)) ck_test_value.store(value);
}
bool ck_test_check(RDRAM_ARG const std::vector<std::uint8_t>& blob, std::string& refusal) {
    ckpt::BlobReader reader(blob);
    unsigned value = 0;
    if (reader.get(value) && value == ck_test_value.load()) return true;
    refusal = "test value changed";
    return false;
}
// The ordering proof's fixture half. take_resume_site has just returned on the rewound thread: its MessageCounters must
// already hold the values from before the parked call, which is only so if idle restored them (in the domain phase)
// before it resumed this thread. Restored later, or not at all, they still hold the abandoned branch's values here.
void ck_check_rewound(std::uint8_t* rdram) {
    const auto thread = this_thread();
    const auto expected = ck_expected.find(thread);
    require(expected != ck_expected.end(), "a rewound guest has no recorded checkpoint counters");
    const auto& live = TO_PTR(OSThread, thread)->context->message_counters;
    require(live.os_ordinal == expected->second.os_ordinal && live.request == expected->second.request && live.active_os_call == 0,
        "a rewound guest re-entered with message counters that were not restored before it ran");
}
// A native producer thread: for each job a guest submitted it numbers its completions with its own counters (bound by
// set_message_producer_identity to the role's shared instance) and retires the task, as the runtime's SP-task thread
// (Sp) and gfx thread (Sp, then Dp) do.
void ck_native_producer(unsigned index, MessageProducerRole role) {
    set_message_producer_identity({role, 0, 1});
    std::uint64_t seen = 0;
    while (!ck_native_stop.load(std::memory_order_acquire) && !exited.load()) {
        auto& job = ck_native_jobs[index];
        const auto sequence = job.sequence.load(std::memory_order_acquire);
        if (sequence == seen) { std::this_thread::sleep_for(1ms); continue; }
        seen = sequence;
        const auto id = job.id.load(std::memory_order_relaxed);
        const auto lifetime = step::queue_generation(static_cast<std::uint32_t>(ck_done_queue));
        scheduler_set_task({id, 0x80004000u + 0x100u * index, 1, 0x80005000u});
        step::enqueue_registered(ck_done_queue, static_cast<OSMesg>(0x1000 + 16 * id + index),
            static_cast<int>(EventMessageSource::Sp), 7, lifetime);
        if (index == 1)
            step::enqueue_registered(ck_done_queue, static_cast<OSMesg>(0x2000 + 16 * id + index),
                static_cast<int>(EventMessageSource::Dp), 9, lifetime);
        scheduler_set_task({});
        step::task_retired();
    }
}
void ck_launch_native(unsigned index, std::uint64_t id) {
    ck_native_jobs[index].id.store(id, std::memory_order_relaxed);
    ck_native_jobs[index].sequence.fetch_add(1, std::memory_order_release);
}

void ck_recv_guest(std::uint8_t* rdram, CkCtx& c) {
    const unsigned site = step::take_resume_site();
    if (site) ck_check_rewound(rdram);
    if (site && ck_quit_on_resume.load()) ultramodern::quit(); // T6: quit while a restore is rewinding this thread
    if (site == site_recv) goto resume;
    if (site) throw std::runtime_error("checkpoint recv guest: unknown resume site");
    for (;;) {
    resume:
        step::site_audit_stamp(rdram, site_recv, false);
        osRecvMesg(rdram, ck_recv_queue, ck_msg_recv, OS_MESG_BLOCK);
        c.acc = c.acc * 31 + *TO_PTR(std::uint32_t, ck_msg_recv);
        ++c.counter;
        *TO_PTR(std::uint32_t, ck_out + 8) = static_cast<std::uint32_t>(c.acc);
    }
}
void ck_send_guest(std::uint8_t* rdram, CkCtx& c) {
    const unsigned site = step::take_resume_site();
    if (site) ck_check_rewound(rdram);
    if (site == ck_site_send) goto resume;
    if (site) throw std::runtime_error("checkpoint send guest: unknown resume site");
    for (;;) {
        c.arg = ++c.counter; // argument set-up precedes the label: the parked call re-executes with the saved r5
    resume:
        step::site_audit_stamp(rdram, ck_site_send, false);
        osSendMesg(rdram, ck_send_queue, static_cast<OSMesg>(c.arg), OS_MESG_BLOCK);
        *TO_PTR(std::uint32_t, ck_out + 12) = static_cast<std::uint32_t>(c.counter);
    }
}
void ck_pair_guest(std::uint8_t* rdram, CkCtx& c) {
    const unsigned site = step::take_resume_site(); // two sites on one queue, taken alternately
    if (site) ck_check_rewound(rdram);
    if (site == site_consumed) goto resume1;
    if (site == ck_site_pair2) goto resume2;
    if (site) throw std::runtime_error("checkpoint pair guest: unknown resume site");
    for (;;) {
    resume1:
        step::site_audit_stamp(rdram, site_consumed, false);
        osRecvMesg(rdram, ck_pair_queue, ck_msg_pair, OS_MESG_BLOCK);
        c.acc = c.acc * 17 + *TO_PTR(std::uint32_t, ck_msg_pair);
        *TO_PTR(std::uint32_t, ck_out + 16) = static_cast<std::uint32_t>(c.acc);
    resume2:
        step::site_audit_stamp(rdram, ck_site_pair2, false);
        osRecvMesg(rdram, ck_pair_queue, ck_msg_pair, OS_MESG_BLOCK);
        c.acc = c.acc * 13 + *TO_PTR(std::uint32_t, ck_msg_pair);
        *TO_PTR(std::uint32_t, ck_out + 20) = static_cast<std::uint32_t>(c.acc);
    }
}
void ck_late_guest(std::uint8_t* rdram) { // parks at a deep, non-whitelisted site (T5)
    for (;;) {
        step::site_audit_stamp(rdram, site_deep_send, true);
        osRecvMesg(rdram, ck_late_queue, NULLPTR, OS_MESG_BLOCK);
    }
}
void ck_main_guest(std::uint8_t* rdram, CkCtx& c) {
    const unsigned site = step::take_resume_site();
    if (site) ck_check_rewound(rdram);
    if (site == site_main_b) goto resume_b;
    if (site == site_main_a) goto resume_a;
    if (site) throw std::runtime_error("checkpoint main guest: unknown resume site");
    osCreateMesgQueue(rdram, main_queue, main_buffer, 1);
    osCreateMesgQueue(rdram, ck_recv_queue, ck_recv_buffer, 1);
    osCreateMesgQueue(rdram, ck_pair_queue, ck_pair_buffer, 1);
    osCreateMesgQueue(rdram, ck_send_queue, ck_send_buffer, 1);
    if (ck_counters_mode) osCreateMesgQueue(rdram, ck_done_queue, ck_done_buffer, 4);
    for (unsigned index = 0; index < 3; ++index) {
        osCreateThread(rdram, ck_threads[index], 31 + index, 8 + index, 0,
            static_cast<s32>(0x8000F000u - 0x800u * index), 3);
        osStartThread(rdram, ck_threads[index]);
    }
    for (;;) {
    resume_b:
        step::site_audit_stamp(rdram, site_main_b, false);
        step::input_boundary(rdram);
        ++c.counter;
        if (ck_input_mode) { // the tape record of this frame, override applied inside exchange
            sk2::input::Frame frame;
            require(sk2::input::exchange(static_cast<std::uint16_t>(sk2::input::replay_cursor()), frame) == sk2::input::Status::ready,
                "the fixture tape ended");
            std::uint64_t folded = 0;
            for (const auto& pad : frame.pads)
                folded = folded * 1000003 + pad.buttons + 7 * static_cast<std::int64_t>(pad.x) + 13 * static_cast<std::int64_t>(pad.y);
            c.arg = c.arg * 31 + folded;
            *TO_PTR(std::uint32_t, ck_out + 24) = static_cast<std::uint32_t>(c.arg);
        }
        if (const auto grow = ck_heap_request.exchange(0)) { // a guest-side heap allocation: write past the bound, raise it
            const auto top = ck_heap_bound.load();
            for (std::uint32_t at = 0; at < grow; ++at)
                rdram[top + at - 0x80000000u] = static_cast<std::uint8_t>(0x80 | ((c.counter + at) & 0x7F));
            ck_heap_bound.store(top + grow);
        }
        if (ck_counters_mode) { // two native tasks, then their three completions, which arrive as one ingress batch
            ck_launch_native(0, step::task_submitted());
            ck_launch_native(1, step::task_submitted());
            for (unsigned completion = 0; completion < 3; ++completion)
                osRecvMesg(rdram, ck_done_queue, ck_msg_done, OS_MESG_BLOCK);
        }
        osSendMesg(rdram, ck_recv_queue, static_cast<OSMesg>(7 * c.counter + 1), OS_MESG_BLOCK);
        osSendMesg(rdram, ck_pair_queue, static_cast<OSMesg>(11 * c.counter + 3), OS_MESG_BLOCK);
        osRecvMesg(rdram, ck_send_queue, ck_token, OS_MESG_BLOCK);
        *TO_PTR(std::uint32_t, ck_out) = static_cast<std::uint32_t>(c.counter);
        *TO_PTR(std::uint32_t, ck_out + 4) = *TO_PTR(std::uint32_t, ck_token);
        if (ck_spawn_late.exchange(false)) {
            osCreateMesgQueue(rdram, ck_late_queue, ck_late_buffer, 1);
            osCreateThread(rdram, ck_threads[3], 36, 11, 0, 0x8000E000, 3);
            osStartThread(rdram, ck_threads[3]);
        }
        step::frame_complete();
    resume_a:
        step::site_audit_stamp(rdram, site_main_a, false);
        osRecvMesg(rdram, main_queue, NULLPTR, OS_MESG_BLOCK);
    }
}
// The fixture's thread-create callback and entry dispatch in one: bind the native context, then run the guest.
void ck_run(std::uint8_t* rdram, std::uint64_t entrypoint) {
    if (entrypoint == 8 && ck_runaway.load()) { // T7: a guest whose dispatch hook never re-parks
        while (!exited.load()) std::this_thread::sleep_for(1ms);
        throw ultramodern::thread_terminated{};
    }
    CkCtx ctx;
    if (entrypoint != 11) ck_enter(&ctx);
    if (entrypoint == 2) ck_main_guest(rdram, ctx);
    else if (entrypoint == 8) ck_recv_guest(rdram, ctx);
    else if (entrypoint == 9) ck_send_guest(rdram, ctx);
    else if (entrypoint == 10) ck_pair_guest(rdram, ctx);
    else ck_late_guest(rdram);
}
void idle_guest(std::uint8_t* rdram) {
    osCreateThread(rdram, main_thread, 2, 2, 0, 0x8000F000, 2);
    osStartThread(rdram, main_thread);
    osSetThreadPri(rdram, NULLPTR, 0);
    for (;;) {
        step::idle(rdram);
        check_running_queue(rdram);
    }
}
void runtime_case(bool finish = false) {
    std::vector<std::uint8_t> rdram(131072);
    memory = rdram.data();
    step::enable();
    step::set_callbacks(fixture_vi, step::advance_timers);
    configure_input();
    set_message_queue_control({});
    set_message_delivery_observer(capture, nullptr);
    init_thread_cleanup();
    std::thread reader([] {
        set_message_producer_identity({MessageProducerRole::gfx, 0, 1});
        for (std::uint64_t id = 1; id <= 2; ++id) {
            while (native_job.load(std::memory_order_acquire) < id && !exited.load()) std::this_thread::sleep_for(1ms);
            while (native_release.load(std::memory_order_acquire) < id && !exited.load()) std::this_thread::sleep_for(1ms);
            if (exited.load()) return;
            // Simulated native task really reads immutable guest input before
            // retirement. Producer diagnostics themselves only copy metadata.
            reader_checksum.fetch_add(memory[0x3200], std::memory_order_relaxed);
            scheduler_set_task({id, 0x80004000, 1, 0x80005000});
            count_allocations = true;
            step::enqueue_registered(completion_queue, 100 + id * 2, static_cast<int>(EventMessageSource::Sp), 7,
                completion_lifetime.load());
            step::enqueue_registered(completion_queue, 101 + id * 2, static_cast<int>(EventMessageSource::Dp), 9,
                completion_lifetime.load());
            count_allocations = false;
            if (allocations) std::terminate();
            real_reader_finished.store(id, std::memory_order_release);
            step::task_retired();
        }
    });
    bool cleaned = false;
    const auto cleanup = [&] {
        if (cleaned) return;
        quit();
        native_release.store(2);
        native_job.store(2);
        reader.join();
        join_thread_cleaner_thread();
        cleaned = true;
    };
    try {
        set_entrypoint_thread();
        osCreateThread(memory, idle_thread, 1, 1, 0, 0x8000E000, 2);
        osStartThread(memory, idle_thread);
        until([] { return step::status().paused || guest_failed.load(); }, "startup did not pause at first input boundary");
        require(!guest_failed.load(), "guest fixture setup failed");
        const auto initial = step::status();
        require(initial.admitted == 0 && initial.completed == 0 && initial.logical_ticks == 0, "bootstrap consumed an input/clock permit");
        require(periodic_drops.load() == 2,
            "full unserviced periodic queues prevented pause or became lossless retries");
        std::this_thread::sleep_for(20ms);
        physical_value.store(0xFFFF);
        require(step::status().logical_ticks == initial.logical_ticks, "paused host delay advanced logical clock");
        require(step::request_steps(1), "first single step rejected");
        until([] { return step::status().completed == 1; }, "full first main step not completed");
        require(!step::status().paused && !step::request_steps(1), "completed frame falsely certified native-reader drain as paused");
        if (finish) {
            step::finish_after_drain();
            std::this_thread::sleep_for(20ms);
            require(!exited.load() && step::tasks_pending() == 1 && step::status().completed == 1,
                "EOF finish quit before the real native reader retired");
            require(completed_bookkeeping.load() == 0, "held completion bookkeeping ran before reader release");
            native_release.store(1);
            until([] { return exited.load(); }, "EOF finish required another step permit to quit");
            // Observe the coordinator's own quit before joining; do not call
            // fixture cleanup/quit to manufacture the terminal transition.
            reader.join();
            join_thread_cleaner_thread();
            cleaned = true;
            const auto terminal = step::status();
            require(terminal.admitted == 1 && terminal.completed == 1 && terminal.pending == 0 &&
                terminal.logical_vis == 0 && terminal.logical_ticks == 0,
                "EOF finish admitted an N+1 update or generated an extra VI");
            require(completed_bookkeeping.load() == 1 && real_reader_finished.load() == 1 &&
                !step::threads_pending() && !guest_failed.load() && !terminal.error[0],
                "EOF finish did not retire real readers/bookkeeping/guest contexts normally");
            unsigned delivered = 0, retried = 0;
            for (std::size_t index = 0; index < delivery_count; ++index) {
                const auto& event = deliveries[index];
                if (event.task_id == 1 && event.outcome == MessageDeliveryOutcome::deliver) ++delivered;
                if (event.task_id == 1 && event.outcome == MessageDeliveryOutcome::requeue) ++retried;
            }
            require(delivered == 2 && retried != 0, "EOF finish dropped a real dual completion or skipped its queue retry");
            return;
        }
        step::request_continue();
        step::request_pause();
        require(step::status().pending == 0 && step::status().admitted == 1, "pause during reader drain admitted another frame");
        native_release.store(1);
        until([] { return step::status().paused; }, "single-step completion bookkeeping did not settle");
        require(completed_bookkeeping.load() == 1 && step::status().admitted == 1, "single permit executed extra input or skipped bookkeeping");
        until([] { return step::begin_presentation(); }, "paused presentation reader gate did not open");
        require(step::request_steps(3), "N-step request rejected");
        std::this_thread::sleep_for(10ms);
        require(!step::status().paused && step::status().admitted == 1, "productive guest resumed through an active presentation reader");
        step::end_presentation();
        until([] { return step::status().admitted == 2 && step::tasks_pending() == 1; }, "second admitted frame did not reach native wait");
        step::request_pause();
        require(step::status().pending == 0 && !step::status().paused, "pause did not clear unadmitted permits or lied about current frame");
        native_release.store(2);
        until([] { return step::status().paused; }, "pause did not finish admitted frame");
        require(step::status().admitted == 2 && step::status().completed == 2 && completed_bookkeeping.load() == 2,
            "pause canceled the admitted frame or retained future permits");
        require(step::request_steps(3), "settled N-step request rejected");
        until([] { return step::status().paused && step::status().completed == 5; }, "three permits did not execute exactly three complete steps");
        step::request_continue();
        until([] { return step::status().completed >= 6; }, "continue did not resume logical admission");
        step::request_pause();
        until([] { return step::status().paused; }, "continue/pause did not settle");
        const auto final = step::status();
        require(final.admitted == final.completed && final.pending == 0, "final pause is not a complete main frontier");
        std::this_thread::sleep_for(20ms);
        require(step::status().logical_ticks == final.logical_ticks && physical_feedback_reads.load() == 0,
            "paused runtime used wall time or physical audio queue feedback");
        cleanup();
        require(!step::threads_pending() && !guest_failed.load(), "normal paused quit left registered guest contexts alive");
        unsigned timer_count = 0, task_deliveries = 0, task_requeues = 0;
        std::uint64_t previous_correlation = 0;
        for (std::size_t index = 0; index < delivery_count; ++index) {
            const auto& event = deliveries[index];
            if (event.queue == static_cast<std::uint32_t>(timer_queue) && event.outcome == MessageDeliveryOutcome::deliver) {
                require(event.message == (timer_count == 0 ? 10u : 20u), "equal-deadline timers did not use logical address order");
                ++timer_count;
            }
            if (event.task_id) {
                require(event.producer.role == MessageProducerRole::gfx && event.producer.generation == 1 &&
                    event.enqueued_generation == completion_lifetime.load() && event.registration_generation != 0,
                    "staged completion lost actual producer/task/registration/lifetime origin");
                require(event.task_type == 1 && event.task_address == 0x80004000 && event.task_data == 0x80005000,
                    "idle release replaced native task metadata");
                if (event.outcome == MessageDeliveryOutcome::requeue) { ++task_requeues; previous_correlation = event.correlation; }
                if (event.outcome == MessageDeliveryOutcome::deliver) {
                    ++task_deliveries;
                    if (event.attempt) require(event.correlation == previous_correlation, "retry correlation changed during frontier staging");
                }
            }
        }
        require(timer_count == 2 && task_deliveries == 4 && task_requeues >= 2, "frontier delivery coverage missing");
    } catch (...) { cleanup(); throw; }
}
void polling_case() {
    std::vector<std::uint8_t> rdram(131072);
    memory = rdram.data();
    polling_fixture = true;
    step::enable();
    step::set_callbacks(fixture_vi, step::advance_timers);
    configure_input();
    set_message_queue_control({});
    set_message_delivery_observer(capture, nullptr);
    init_thread_cleanup();
    std::thread reader([] {
        set_message_producer_identity({MessageProducerRole::gfx, 0, 1});
        while (!native_job.load(std::memory_order_acquire) && !exited.load())
            std::this_thread::sleep_for(1ms);
        while (!native_release.load(std::memory_order_acquire) && !exited.load())
            std::this_thread::sleep_for(1ms);
        if (exited.load()) return;
        reader_checksum.fetch_add(memory[0x3200]);
        scheduler_set_task({1, 0x80004000, 1, 0x80005000});
        const auto lifetime = step::queue_generation(static_cast<std::uint32_t>(completion_queue));
        step::enqueue_registered(completion_queue, 77, static_cast<int>(EventMessageSource::Dp), 7, lifetime);
        step::enqueue_registered(completion_queue, 78, static_cast<int>(EventMessageSource::Dp), 7, lifetime);
        real_reader_finished.store(1, std::memory_order_release);
        step::task_retired();
    });
    const auto cleanup = [&] {
        quit();
        reader.join();
        join_thread_cleaner_thread();
    };
    try {
        set_entrypoint_thread();
        osCreateThread(memory, idle_thread, 1, 1, 0, 0x8000E000, 2);
        osStartThread(memory, idle_thread);
        until([] { return step::status().paused || guest_failed.load(); }, "poll fixture did not reach initial pause");
        require(!guest_failed.load() && step::request_steps(1), "poll fixture could not admit one frame");
        until([] { return nested_poll_entered.load() || guest_failed.load(); }, "nested poll never ran behind main");
        require(!guest_failed.load() && step::tasks_pending() == 1 && !step::status().paused,
            "poll continuation falsely certified a pause or lost its native work");
        std::this_thread::sleep_for(20ms);
        require(!main_poll_returned.load() && !nested_poll_returned.load() && !step::begin_presentation(),
            "pollers or presentation crossed an outstanding native reader");
        native_release.store(1, std::memory_order_release);
        until([] { return step::status().paused || guest_failed.load(); }, "polling frame did not settle");
        require(!guest_failed.load() && main_poll_returned.load() && nested_poll_returned.load(),
            "polling dependency did not execute both guest continuations");
        const auto final = step::status();
        require(final.admitted == 1 && final.completed == 1 && final.logical_vis == 0 &&
            final.logical_ticks == 0 && final.pending == 0, "polling frontier changed step/clock accounting");
        unsigned si_deliveries = 0, native_deliveries = 0, native_retries = 0;
        std::uint64_t retry_correlation = 0;
        for (std::size_t index = 0; index < delivery_count; ++index) {
            const auto& event = deliveries[index];
            if (event.source == static_cast<unsigned>(EventMessageSource::Si)) {
                require(event.producer.role == MessageProducerRole::guest && event.producer.thread == 6 &&
                    event.request && event.correlation && event.context == MessageDeliveryContext::wait,
                    "poll frontier replaced SI request provenance or ordinary idle delivery");
                ++si_deliveries;
            }
            if (event.task_id == 1) {
                require(event.registration_generation == 7 && event.enqueued_generation != 0 &&
                    event.producer.role == MessageProducerRole::gfx, "poll frontier lost native origin");
                if (event.outcome == MessageDeliveryOutcome::requeue) {
                    ++native_retries;
                    retry_correlation = event.correlation;
                } else if (event.outcome == MessageDeliveryOutcome::deliver) {
                    ++native_deliveries;
                    if (event.attempt) require(event.correlation == retry_correlation,
                        "poll retry changed correlation");
                }
            }
        }
        require(si_deliveries == 1 && native_deliveries == 2 && native_retries != 0,
            "poll fixture missed SI, native-reader or lossless-retry coverage");
    } catch (...) { cleanup(); throw; }
    cleanup();
    require(!step::threads_pending(), "poll fixture retained guest contexts after quit");
}

void negative_case(bool overflow) {
    std::vector<std::uint8_t> rdram(65536);
    auto* bytes = rdram.data();
    step::enable();
    set_message_queue_control({});
    osCreateMesgQueue(bytes, completion_queue, completion_buffer, 1);
    set_message_producer_identity({MessageProducerRole::gfx, 0, 1});
    const auto lifetime = step::queue_generation(static_cast<std::uint32_t>(completion_queue));
    bool failed = false;
    try {
        if (overflow) for (unsigned index = 0; index < 4097; ++index)
            step::enqueue_registered(completion_queue, index, 1, 7, lifetime);
        else {
            step::enqueue_registered(completion_queue, 1, 1, 7, lifetime);
            osCreateMesgQueue(bytes, completion_queue, completion_buffer, 1);
            step::drain_ingress(bytes);
        }
    } catch (const step::Failure&) { failed = true; }
    require(failed && exited.load() && step::status().error[0], "capacity/lifetime error did not fail explicitly before dropping a completion");
}
void default_case() {
    std::vector<std::uint8_t> storage(65536);
    auto* rdram = storage.data();
    require(!step::enabled(), "default unexpectedly enabled frame stepping");
    input::callbacks_t callbacks{};
    callbacks.get_input = get_input;
    callbacks.get_connected_device_info = [](int) {
        return input::connected_device_info_t{input::Device::Controller, input::Pak::RumblePak};
    };
    input::set_callbacks(callbacks);
    std::uint8_t mask = 0;
    osContInit(rdram, si_queue, &mask, pads_address);
    require(mask == 15 && TO_PTR(OSContStatus, pads_address)->status == 1,
        "default-off topology/Pak query was normalized");
    physical_value.store(0x1234);
    osContStartReadData(rdram, si_queue);
    physical_value.store(0x4321);
    std::array<OSContPad, 4> pads{};
    osContGetReadData(pads.data());
    require(pads[0].button == 0x4321 && pads[1].err_no == 8,
        "default-off controller read timing/errors changed");
    audio_callbacks_t audio{};
    audio.get_frames_remaining = host_audio_depth;
    set_audio_callbacks(audio);
    require(get_remaining_audio_bytes() != 0 && physical_feedback_reads.load() == 1,
        "default-off audio stopped using physical queue feedback");
    // Hidden frames are inert without frame stepping: nothing is hidden, nothing is muted, no step request exists.
    {
        static std::atomic<unsigned> queued{0};
        audio.queue_samples = [](int16_t*, size_t) { queued.fetch_add(1); };
        set_audio_callbacks(audio);
        queue_audio_buffer(rdram, pads_address, 64);
        require(queued.load() == 1 && !step::hidden::active() && !step::hidden::mute_audio() &&
            !step::request_steps(1, 1) && step::hidden::counters().audio_buffers_muted == 0 &&
            step::hidden::counters().frames == 0, "default-off hidden-frame hooks were not inert");
    }
    // Parked-site audit calls are inert, allocation-free and never touch a thread record while the audit is off.
    require(!step::site_audit_enabled(), "default unexpectedly installed the site audit");
    count_allocations = true;
    allocations = 0;
    step::site_audit_stamp(rdram, 0x80070A00, true);
    step::site_audit_park(rdram, step::ParkKind::recv, main_queue, 0);
    step::site_audit_unpark(rdram);
    count_allocations = false;
    require(allocations == 0, "default-off site audit calls allocated");
    // Checkpointing is inert while off: no resume site, no restored-park state, no operation, no allocation.
    count_allocations = true;
    allocations = 0;
    const auto resume_site = step::take_resume_site();
    const bool resuming_off = step::resuming();
    const bool checkpoint_on = ckpt::enabled() || step::request_checkpoint() || step::request_restore(false);
    count_allocations = false;
    require(resume_site == 0 && !resuming_off && !checkpoint_on && allocations == 0,
        "default-off checkpoint hooks were not inert");
    require(!step::checkpoint_status().present && step::checkpoint_status().last == "none",
        "default-off checkpoint status is not empty");
    const auto before = osGetTime();
    std::this_thread::sleep_for(2ms);
    require(osGetTime() > before, "default-off clock was frozen");
    quit();
    require(exited.load() && !step::threads_pending(), "default-off quit caller regressed");
}
void environment(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}
void protocol_case(bool fatal = false) {
    const auto root = std::filesystem::temp_directory_path() /
        ("sk2-frame-step-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(root);
    const auto command = root / "command.json", status = root / "status.json";
    environment("SK2_FRAME_STEP", "1");
    environment("SK2_FRAME_STEP_CONTROL", command.string());
    environment("SK2_FRAME_STEP_STATUS", status.string());
    const auto send = [&](const char* text) {
        const auto temporary = root / "command.tmp";
        { std::ofstream file(temporary); file << text; }
#ifdef _WIN32
        std::filesystem::remove(command);
#endif
        std::filesystem::rename(temporary, command);
    };
    const auto read_status = [&] {
        nlohmann::json snapshot;
        until([&] {
            std::ifstream file(status);
            snapshot = nlohmann::json::parse(file, nullptr, false);
            return snapshot.is_object();
        }, "status publication did not provide a valid object");
        return snapshot;
    };
    try {
        { std::ofstream file(status); file << "foreign"; }
        bool refused = false;
        try { sk2::frame_step::start(); } catch (const std::runtime_error&) { refused = true; }
        require(refused && !step::enabled(), "pre-existing status file was overwritten");
        std::filesystem::remove(status);
        sk2::frame_step::start();
        send("{\"sequence\":1,\"command\":\"step\",\"count\":1}");
        until([&] { const auto value = read_status(); return value.is_object() && value["sequence"] == 1; }, "step rejection was not acknowledged");
        require(read_status()["accepted"] == false, "booting step was accepted before pause frontier");
        send("{\"sequence\":1,\"command\":\"continue\"}");
        std::this_thread::sleep_for(50ms);
        require(!step::status().running && read_status()["accepted"] == false, "same sequence was executed twice");
        send("{\"sequence\":2,\"command\":\"continue\"}");
        until([&] { return step::status().running; }, "continue control was not applied");
        send("{\"sequence\":3,\"command\":\"status\"}");
        until([&] { const auto value = read_status(); return value.is_object() && value["sequence"] == 3; }, "status sequence did not advance");
        send("{\"command\":\"pause\"}");
        until([&] { const auto value = read_status(); return value.is_object() && value["accepted"] == false; }, "invalid sequence was not rejected");
        require(read_status()["sequence"] == 3 && step::status().running, "invalid command changed sequence or admission mode");
        send("{\"sequence\":4,\"command\":\"pause\"}");
        until([&] { const auto value = read_status(); return value.is_object() && value["sequence"] == 4 && value["accepted"] == true; }, "pause control acknowledgement missing");
        send("{\"sequence\":5,\"command\":\"invalid\"}");
        until([&] { const auto value = read_status(); return value.is_object() && value["sequence"] == 5 && value["accepted"] == false; }, "command rejection acknowledgement missing");
        require(read_status()["mode"] != "stopped", "command rejection was published as runtime fatal");
        if (fatal) {
            try { step::fail("protocol fixture runtime fault"); } catch (const step::Failure&) {}
            until([&] { const auto value = read_status(); return value.is_object() && value["mode"] == "stopped" && value["error"] == "protocol fixture runtime fault"; },
                "runtime fault did not immediately publish stopped with its reason");
        }
        sk2::frame_step::stop();
        const auto final = read_status();
        require(final["mode"] == "stopped" && final["controller_profile"] == "virtual-four-no-pak-v1", "final protocol status/profile missing");
        require(final["error"] == (fatal ? "protocol fixture runtime fault" : ""),
            "final status confused command rejection with runtime failure");
        std::filesystem::remove_all(root);
    } catch (...) { sk2::frame_step::stop(); std::filesystem::remove_all(root); throw; }
}
std::vector<nlohmann::json> read_audit_lines(const std::filesystem::path& path) {
    std::vector<nlohmann::json> lines;
    std::ifstream file(path);
    for (std::string text; std::getline(file, text);) lines.push_back(nlohmann::json::parse(text));
    return lines;
}
void site_audit_case() {
    std::vector<std::uint8_t> rdram(131072);
    memory = rdram.data();
    audit_fixture = true;
    const auto root = std::filesystem::temp_directory_path() /
        ("sk2-site-audit-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(root);
    const auto path = root / "site-audit.jsonl";
    step::enable();
    step::set_callbacks(fixture_vi, step::advance_timers);
    configure_input();
    set_message_queue_control({});
    init_thread_cleanup();
    bool joined = false;
    std::vector<nlohmann::json> lines;
    try {
        { std::ofstream file(path); file << "existing\n"; }
        bool refused = false;
        try { sk2::frame_step::start_site_audit(path, static_cast<std::uint32_t>(audit_tick_address)); }
        catch (const std::runtime_error&) { refused = true; }
        require(refused && !step::site_audit_enabled(), "pre-existing audit log was installed");
        { std::ifstream file(path); std::string kept; std::getline(file, kept);
          require(kept == "existing", "pre-existing audit log was overwritten"); }
        std::filesystem::remove(path);
        sk2::frame_step::start_site_audit(path, static_cast<std::uint32_t>(audit_tick_address));
        require(step::site_audit_enabled(), "audit observer was not installed");
        set_entrypoint_thread();
        osCreateThread(memory, idle_thread, 1, 1, 0, 0x8000E000, 2);
        osStartThread(memory, idle_thread);
        until([] { return step::status().paused || guest_failed.load(); }, "audit fixture did not reach its first pause");
        require(!guest_failed.load(), "audit fixture guest setup failed");
        const auto advance = [](std::uint64_t count, std::uint64_t completed) {
            require(step::request_steps(count), "audit fixture step rejected");
            until([=] { return step::status().paused && step::status().completed == completed; },
                "audit fixture step did not settle");
        };
        advance(1, 1);
        advance(1, 2);
        advance(3, 5);
        step::request_pause(); // Re-settles the same frontier: counted as a settle, not written again.
        until([] { return step::status().paused; }, "redundant pause did not re-settle");
        quit();
        join_thread_cleaner_thread();
        joined = true;
        require(!guest_failed.load() && !step::status().error[0], "audit fixture failed");
        sk2::frame_step::stop();
        lines = read_audit_lines(path);
    } catch (...) {
        if (!joined) { quit(); join_thread_cleaner_thread(); }
        sk2::frame_step::stop();
        std::filesystem::remove_all(root);
        throw;
    }
    std::filesystem::remove_all(root);
    require(lines.size() == 6, "audit log is not header + four distinct frontiers + footer");
    require(lines[0] == nlohmann::json({{"type", "header"}, {"format", "sk2-site-audit"}, {"version", 1},
        {"policy", "idle-frontier-v1"}, {"tick_vram", static_cast<std::uint32_t>(audit_tick_address)}}),
        "audit header changed");
    require(lines[5] == nlohmann::json({{"type", "end"}, {"settles", 5}, {"records", 4}, {"error", ""}}),
        "audit footer did not count settles/records or a redundant re-settle was written");
    const auto guest = [](const nlohmann::json& line, int id) -> const nlohmann::json& {
        for (const auto& entry : line["threads"]) if (entry["id"] == id) return entry;
        throw std::runtime_error("audit record misses a registered guest");
    };
    const auto address = [](s32 value) { return static_cast<std::uint32_t>(value); };
    const std::array<std::uint64_t, 4> frames{0, 1, 2, 5};
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const auto& line = lines[1 + index];
        require(line["type"] == "settle" && line["seq"] == index && line["admitted"] == frames[index] &&
            line["completed"] == frames[index] && line["main_tick"] == frames[index] &&
            line["logical_ticks"] == line["logical_vis"].get<std::uint64_t>() * 781250 &&
            line["run_queue_empty"] == true && line["ingress_empty"] == true && line["polling_zero"] == true &&
            line["tasks_pending_zero"] == true && line["threads"].size() == 5,
            "settle record lost its frontier, main tick or native sanity facts");
        const auto& coordinator = guest(line, 1);
        require(coordinator["kind"] == "running" && coordinator["os_thread"] == address(idle_thread) &&
            coordinator["queue"].is_null() && coordinator["args"].is_null() && coordinator["site"].is_null() &&
            coordinator["site_id"] == "running" && coordinator["deep"] == false && coordinator["verified"].is_null(),
            "idle guest was not reported as the running coordinator");
        const auto& primary = guest(line, 2);
        require(primary["os_thread"] == address(main_thread) && primary["deep"] == false && primary["verified"] == true,
            "main guest identity or independent corroboration missing");
        if (index == 0) {
            require(primary["kind"] == "admission_waiter" && primary["queue"].is_null() && primary["args"].is_null() &&
                primary["site"] == site_main_b && primary["site_id"] == "8006DBB0",
                "first frontier did not park main at the stamped admission site");
        } else {
            require(primary["kind"] == "recv" && primary["queue"] == address(main_queue) &&
                primary["args"] == nlohmann::json::array({address(main_queue), 0, 1}) &&
                primary["site"] == site_main_a && primary["site_id"] == "8006DB08",
                "later frontier did not park main at the stamped receive site");
        }
        const auto& receiver = guest(line, 21);
        require(receiver["os_thread"] == address(audit_threads[0]) && receiver["kind"] == "recv" &&
            receiver["queue"] == address(audit_recv_queue) &&
            receiver["args"] == nlohmann::json::array({address(audit_recv_queue), address(audit_message), 1}) &&
            receiver["site"] == site_recv && receiver["site_id"] == "80070A00" && receiver["deep"] == false &&
            receiver["verified"] == true, "stamped blocking receive was misreported");
        const auto& sender = guest(line, 22);
        require(sender["os_thread"] == address(audit_threads[1]) && sender["kind"] == "send" &&
            sender["queue"] == address(audit_send_queue) &&
            sender["args"] == nlohmann::json::array({address(audit_send_queue), 8, 1}) &&
            sender["site"] == site_deep_send && sender["site_id"] == "8003B1E0" && sender["deep"] == true &&
            sender["verified"] == true, "stamped deep blocking send was misreported");
        const auto& plain = guest(line, 23);
        require(plain["os_thread"] == address(audit_threads[2]) && plain["kind"] == "recv" &&
            plain["queue"] == address(audit_plain_queue) &&
            plain["args"] == nlohmann::json::array({address(audit_plain_queue), 0, 1}) &&
            plain["site"].is_null() && plain["site_id"] == "?recv:80005400" && plain["deep"] == false &&
            plain["verified"] == true, "a spent stamp labelled a later unstamped park");
    }
}
void site_audit_protocol_case() {
    const auto root = std::filesystem::temp_directory_path() /
        ("sk2-site-audit-protocol-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(root);
    const auto command = root / "command.json", status = root / "status.json", log = root / "site-audit.jsonl";
    const auto refuses = [](const char* message) {
        bool refused = false;
        try { sk2::frame_step::start(); } catch (const std::runtime_error&) { refused = true; }
        require(refused && !step::enabled() && !step::site_audit_enabled(), message);
    };
    try {
        environment("SK2_FRAME_STEP", "");
        environment("SK2_FRAME_STEP_CONTROL", "");
        environment("SK2_FRAME_STEP_STATUS", "");
        environment("SK2_SITE_AUDIT_LOG", log.string());
        refuses("an audit log without frame stepping was accepted");
        require(!std::filesystem::exists(log), "an audit log was created without frame stepping");
        environment("SK2_FRAME_STEP", "1");
        environment("SK2_FRAME_STEP_CONTROL", command.string());
        environment("SK2_FRAME_STEP_STATUS", status.string());
        { std::ofstream file(log); file << "existing\n"; }
        refuses("a pre-existing audit log was accepted");
        { std::ifstream file(log); std::string kept; std::getline(file, kept);
          require(kept == "existing", "a pre-existing audit log was overwritten"); }
        std::filesystem::remove(log);
        environment("SK2_SITE_AUDIT_LOG", status.string());
        refuses("an audit log aliasing the status file was accepted");
        environment("SK2_SITE_AUDIT_LOG", command.string());
        refuses("an audit log aliasing the control file was accepted");
        environment("SK2_SITE_AUDIT_LOG", log.string());
        sk2::frame_step::start();
        require(step::enabled() && step::site_audit_enabled(), "start() did not install the requested audit");
        sk2::frame_step::stop();
        const auto lines = read_audit_lines(log);
        require(lines.size() == 2 && lines[0]["type"] == "header" &&
            lines[1] == nlohmann::json({{"type", "end"}, {"settles", 0}, {"records", 0}, {"error", ""}}),
            "an audit without any frontier is not exactly header + empty footer");
        std::filesystem::remove_all(root);
    } catch (...) { sk2::frame_step::stop(); std::filesystem::remove_all(root); throw; }
}

// Brings up the checkpoint fixture exactly like a booted runtime: frame stepping, the real runtime domains, the
// fixture's own domain and thread-context callbacks, a trace, then the idle/main/service guests up to the first pause.
struct CkRun {
    std::vector<std::uint8_t> rdram = std::vector<std::uint8_t>(131072);
    std::filesystem::path root, trace, control, status;
    bool joined = false;
    explicit CkRun(std::uint32_t watchdog_ms = 5000, bool site_audit = false, bool through_control = false, bool heap = false,
                   bool counters = false) {
        memory = rdram.data();
        ck_counters_mode = counters;
        if (counters) {
            delivery_count = 0;
            set_message_delivery_observer(capture, nullptr); // before any guest thread exists
        }
        ck_heap_mode = heap;
        ck_fixture = true;
        root = std::filesystem::temp_directory_path() /
            ("sk2-checkpoint-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directory(root);
        trace = root / "trace.jsonl";
        if (through_control) { // the product path: sk2::frame_step::start() enables stepping and serves the control file
            control = root / "command.json";
            status = root / "status.json";
            environment("SK2_FRAME_STEP", "1");
            environment("SK2_FRAME_STEP_CONTROL", control.string());
            environment("SK2_FRAME_STEP_STATUS", status.string());
            environment("SK2_SITE_AUDIT_LOG", "");
            environment("SK2_INPUT_REPLAY", "");
            sk2::frame_step::start();
        } else step::enable();
        step::set_callbacks(fixture_vi, step::advance_timers);
        configure_input();
        set_message_queue_control({});
        init_thread_cleanup();
        ckpt::Config config;
        config.extents = ck_extents;
        config.address_limit = 0x20000;
        config.verify_extent = true;
        config.site_allowed = ck_site_allowed;
        config.validate = ck_validate;
        config.thread_save = ck_thread_save;
        config.thread_stage = ck_thread_stage;
        config.marker = ck_marker;
        config.frontier = ck_frontier;
        config.watchdog_ms = watchdog_ms;
        config.lean = ck_lean;
        ckpt::enable(config);
        ckpt::register_timer_domain();
        ckpt::register_audio_domain();
        ckpt::register_input_domain();
        ckpt::register_domain({"ck_test", ck_test_save, ck_test_restore, ck_test_check});
        if (heap) ckpt::register_domain({"ck_heap", ck_heap_save, ck_heap_restore, nullptr});
        if (ck_input_mode) ckpt::register_domain({"ck_tape", ck_tape_save, ck_tape_restore, ck_tape_check});
        if (!ck_lean) ckpt::open_trace(trace); // lean mode has no RDRAM hashes, so no trace
        if (!ck_timing_path.empty()) step::timing::open(ck_timing_path, ck_lean, !ck_lean, true);
        if (site_audit) sk2::frame_step::start_site_audit(root / "site-audit.jsonl", static_cast<std::uint32_t>(ck_out));
        set_entrypoint_thread();
        osCreateThread(memory, idle_thread, 1, 1, 0, 0x8000E000, 2);
        osStartThread(memory, idle_thread);
        until([] { return step::status().paused || guest_failed.load(); }, "checkpoint fixture did not reach its first pause");
        require(!guest_failed.load(), "checkpoint fixture guest setup failed");
        if (counters) {
            ck_native_stop.store(false);
            ck_native_threads.emplace_back(ck_native_producer, 0u, MessageProducerRole::sp_task);
            ck_native_threads.emplace_back(ck_native_producer, 1u, MessageProducerRole::gfx);
        }
    }
    void stop_natives() {
        ck_native_stop.store(true);
        for (auto& thread : ck_native_threads) if (thread.joinable()) thread.join();
        ck_native_threads.clear();
        if (ck_counters_mode) set_message_delivery_observer(nullptr, nullptr); // after every guest and native thread joined
    }
    void finish() { quit(); join_thread_cleaner_thread(); stop_natives(); joined = true; sk2::frame_step::stop(); }
    void cleanup() { std::error_code ignored; std::filesystem::remove_all(root, ignored); }
    void abort() noexcept {
        try { if (!joined) { quit(); join_thread_cleaner_thread(); } stop_natives(); sk2::frame_step::stop(); } catch (...) {}
        cleanup();
    }
};

// 0 checkpoint, 1 restore, 2 verify-only restore. Waits for the operation's result and the next settle.
step::CheckpointStatus ck_op(int operation) {
    const auto before = step::checkpoint_status().operations;
    require(operation == 0 ? step::request_checkpoint() : step::request_restore(operation == 2),
        "checkpoint operation request was rejected");
    until([=] { return step::checkpoint_status().operations > before && step::status().paused; },
        "checkpoint operation did not finish");
    return step::checkpoint_status();
}
void ck_step(std::uint64_t count) {
    const auto target = step::status().completed + count;
    require(step::request_steps(count), "checkpoint fixture step was rejected");
    until([=] { const auto state = step::status(); return state.paused && state.completed == target; },
        "checkpoint fixture step did not settle");
}

// Everything observable at a paused frontier: counters, RDRAM, the guest-derived outputs and domain digests (the last one, ck_tape,
// only in the tape-driven fixtures: a session and the straight replay of its committed tape must digest equal).
struct CkSnap {
    std::uint64_t completed = 0, vis = 0, hash = 0;
    std::array<std::uint32_t, 6> out{};
    std::array<std::uint64_t, 6> domains{};
    bool operator==(const CkSnap&) const = default;
};
CkSnap ck_snap(std::uint8_t* rdram) {
    CkSnap result;
    const auto state = step::status();
    result.completed = state.completed;
    result.vis = state.logical_vis;
    result.hash = ckpt::rdram_hash(rdram);
    for (unsigned index = 0; index < result.out.size(); ++index)
        result.out[index] = *TO_PTR(std::uint32_t, ck_out + static_cast<s32>(4 * index));
    const std::array<const char*, 5> names{"frame_step", "message_queues", "timers", "audio", "controllers"};
    for (std::size_t index = 0; index < names.size(); ++index)
        require(ckpt::domain_digest(rdram, names[index], result.domains[index]), "a domain refused a digest at a frontier");
    if (ck_input_mode) require(ckpt::domain_digest(rdram, "ck_tape", result.domains[5]), "the ck_tape domain refused a digest at a frontier");
    return result;
}
// T8: no operation may leave a baton signal behind (a leaked signal would release a parked guest early).
void ck_semaphores(std::uint8_t* rdram) {
    for (const s32 thread : {idle_thread, main_thread, ck_threads[0], ck_threads[1], ck_threads[2]}) {
        const auto* context = TO_PTR(OSThread, thread)->context;
        require(context && context->running.availableApprox() == 0, "an operation left a baton signal on a thread");
    }
}
bool ck_contains(const std::vector<std::string>& values, const char* text) {
    for (const auto& value : values) if (value == text) return true;
    return false;
}

// The trace contract RestoreTools' comparators rely on: no header, typed lines, 128 chunk hashes, 16-digit lowercase hex,
// an exact footer; and every restored pass repeats its checkpoint pass line for line.
void ck_check_trace(const std::filesystem::path& path, std::size_t checkpoints, std::size_t restores) {
    const auto hex = [](const nlohmann::json& value) {
        if (!value.is_string()) return false;
        const auto& text = value.get_ref<const std::string&>();
        if (text.size() != 16) return false;
        for (const char ch : text) if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
        return true;
    };
    std::vector<nlohmann::json> lines;
    {
        std::ifstream file(path);
        std::string text;
        while (std::getline(file, text)) {
            auto line = nlohmann::json::parse(text, nullptr, false);
            require(line.is_object() && line.contains("type"), "trace line is not a typed JSON object");
            lines.push_back(std::move(line));
        }
    }
    require(lines.size() >= 2 && lines.front()["type"] == "frontier", "the trace must start with a frontier line");
    const auto& footer = lines.back();
    require(footer["type"] == "end" && footer.size() == 3 && footer.contains("frontiers") && footer.contains("markers"),
        "trace footer is not exactly {type,frontiers,markers}");
    struct Group { nlohmann::json base; std::uint64_t completed = 0; std::vector<std::vector<nlohmann::json>> passes; };
    std::vector<Group> groups; // pass 0 = frontiers after the checkpoint marker, pass k = after the k-th restore marker
    nlohmann::json last_frontier;
    std::size_t frontiers = 0, markers = 0, saved = 0, restored = 0;
    for (std::size_t index = 0; index + 1 < lines.size(); ++index) {
        const auto& line = lines[index];
        if (line["type"] == "marker") {
            require(line.size() == 4 && line["completed"].is_number_unsigned() && line["logical_vis"].is_number_unsigned(),
                "trace marker shape changed");
            ++markers;
            if (line["event"] == "checkpoint") {
                ++saved;
                groups.push_back({last_frontier, line["completed"].get<std::uint64_t>(), {}});
            } else {
                require(line["event"] == "restore" && !groups.empty(), "trace marker event is unknown or precedes a checkpoint");
                ++restored;
            }
            groups.back().passes.emplace_back();
        } else {
            require(line["type"] == "frontier" && line.size() == 7 && line["completed"].is_number_unsigned() &&
                line["logical_vis"].is_number_unsigned() && hex(line["rdram_hash"]) && hex(line["park_digest"]) &&
                line["chunks"].is_array() && line["chunks"].size() == 128 && line["domains"].is_object(),
                "trace frontier shape changed");
            for (const auto& chunk : line["chunks"]) require(hex(chunk), "trace chunk hash is not 16 lowercase hex digits");
            for (const auto& domain : line["domains"].items()) require(hex(domain.value()), "trace domain digest is not hex");
            ++frontiers;
            last_frontier = line;
            if (!groups.empty()) groups.back().passes.back().push_back(line);
        }
    }
    require(footer["frontiers"] == frontiers && footer["markers"] == markers, "trace footer counts are wrong");
    require(saved == checkpoints && restored == restores, "trace marker counts do not match the operations");
    for (const auto& group : groups) {
        const auto& original = group.passes.front();
        require(!group.base.is_null() && group.base["completed"] == group.completed,
            "the checkpointed frontier has no line before its marker");
        for (std::size_t index = 0; index < original.size(); ++index)
            require(original[index]["completed"].get<std::uint64_t>() >
                    (index ? original[index - 1]["completed"].get<std::uint64_t>() : group.completed),
                "a checkpoint pass is not strictly increasing past the checkpoint frontier");
        for (std::size_t number = 1; number < group.passes.size(); ++number) {
            auto pass = group.passes[number];
            if (!pass.empty() && pass.front()["completed"] == group.completed) {
                require(pass.front() == group.base, "the restored frontier differs from the checkpointed frontier line");
                pass.erase(pass.begin());
            }
            for (std::size_t index = 0; index < pass.size() && index < original.size(); ++index)
                require(pass[index] == original[index], "a restored pass diverged from its checkpoint pass in the trace");
        }
    }
    // The frontier/marker callbacks (what becomes the determinism log's boundary records) follow the trace's order exactly,
    // and keep the ordering guarantee: a restore is immediately followed by the restored frontier, a checkpoint is
    // immediately preceded by its frontier.
    std::vector<std::string> expected;
    for (std::size_t index = 0; index + 1 < lines.size(); ++index) {
        const auto& line = lines[index];
        const std::string kind = line["type"] == "frontier" ? std::string("frontier") : line["event"].get<std::string>();
        expected.push_back(kind + ":" + std::to_string(line["completed"].get<std::uint64_t>()) + ":" +
                           std::to_string(line["logical_vis"].get<std::uint64_t>()));
    }
    if (ck_boundary != expected) {
        std::string detail;
        for (const auto& entry : ck_boundary) detail += entry + " ";
        throw std::runtime_error("the frontier/marker callbacks do not follow the trace's order: " + detail);
    }
    for (std::size_t index = 0; index < ck_boundary.size(); ++index) {
        const auto& entry = ck_boundary[index];
        const std::string tail = entry.substr(entry.find(':'));
        if (entry.rfind("restore:", 0) == 0)
            require(index + 1 < ck_boundary.size() && ck_boundary[index + 1] == "frontier" + tail,
                "a restore record is not immediately followed by the restored frontier");
        if (entry.rfind("checkpoint:", 0) == 0)
            require(index > 0 && ck_boundary[index - 1] == "frontier" + tail,
                "a checkpoint record does not immediately follow its frontier");
    }
}

// Test hook for out-of-process tools (compare-restore.py, inspect-site-audit.py): SK2_CHECKPOINT_TEST_KEEP=<dir> keeps
// copies of the run's trace and, when there is one, its site-audit log.
void ck_keep(const CkRun& run, const char* tag) {
    const char* keep = std::getenv("SK2_CHECKPOINT_TEST_KEEP");
    if (!keep) return;
    const std::filesystem::path directory(keep);
    std::filesystem::copy_file(run.trace, directory / (std::string(tag) + "-trace.jsonl"),
        std::filesystem::copy_options::overwrite_existing);
    if (std::filesystem::exists(run.root / "site-audit.jsonl"))
        std::filesystem::copy_file(run.root / "site-audit.jsonl", directory / (std::string(tag) + "-site-audit.jsonl"),
            std::filesystem::copy_options::overwrite_existing);
}

void checkpoint_case() {
    CkRun run;
    try {
        auto* rdram = run.rdram.data();
        const auto s0 = ck_snap(rdram);
        require(s0.completed == 0 && !step::checkpoint_status().present && step::checkpoint_status().last == "none",
            "the fixture did not start at an empty frontier 0");
        // Checkpoint at frontier 0 (main parked at its admission gate).
        auto result = ck_op(0);
        require(result.last == "saved" && result.present && result.saves == 1 && result.completed == 0 &&
            result.rdram_hash == s0.hash && result.error.empty(), "checkpoint did not report a clean save of frontier 0");
        result = ck_op(2);
        require(result.last == "verified" && result.diff.empty(), "verify at the checkpoint frontier reported a difference");
        require(ck_snap(rdram) == s0, "verify-only changed state");
        // T1: save -> k=5 -> restore -> k=5, identical at every frontier.
        std::array<CkSnap, 5> original;
        for (auto& snap : original) { ck_step(1); snap = ck_snap(rdram); }
        require(original[4].out != s0.out && original[4].out[0] == 5, "the fixture frames produced no derived output");
        const auto late = ck_snap(rdram);
        result = ck_op(2); // T4: verify-only reports what changed and mutates nothing
        require(result.last == "verified" && ck_contains(result.diff, "rdram") && ck_contains(result.diff, "frame_step") &&
            ck_contains(result.diff, "threads"),
            "verify-only did not report the divergence from the checkpoint");
        require(ck_snap(rdram) == late, "verify-only changed state");
        result = ck_op(1);
        require(result.last == "restored" && result.restores == 1 && result.error.empty(), "restore did not succeed");
        require(ck_snap(rdram) == s0, "restore did not return to the checkpoint frontier");
        ck_semaphores(rdram);
        for (std::size_t index = 0; index < original.size(); ++index) {
            ck_step(1);
            require(ck_snap(rdram) == original[index], "the restored run diverged from the original run");
        }
        // T3: restore right after restore, twice, from the one checkpoint; restoring is idempotent.
        for (unsigned again = 0; again < 2; ++again) {
            require(ck_op(1).last == "restored", "repeated restore did not succeed");
            require(ck_snap(rdram) == s0, "repeated restore did not return to the checkpoint frontier");
            ck_semaphores(rdram);
        }
        // T2: a second checkpoint at frontier 3 (main parked at its VI wait), k=30.
        for (unsigned index = 0; index < 3; ++index) ck_step(1);
        const auto s3 = ck_snap(rdram);
        result = ck_op(0);
        require(result.last == "saved" && result.saves == 2 && result.completed == 3 && result.rdram_hash == s3.hash,
            "second checkpoint did not report frontier 3");
        std::array<CkSnap, 30> original30;
        for (auto& snap : original30) { ck_step(1); snap = ck_snap(rdram); }
        for (unsigned pass = 0; pass < 2; ++pass) {
            require(ck_op(1).last == "restored", "restore at k=30 did not succeed");
            require(ck_snap(rdram) == s3, "restore did not return to frontier 3");
            ck_semaphores(rdram);
            for (std::size_t index = 0; index < original30.size(); ++index) {
                ck_step(1);
                require(ck_snap(rdram) == original30[index], "the k=30 restored run diverged");
            }
        }
        // A multi-frame step command across the restore.
        require(ck_op(0).last == "saved", "third checkpoint did not succeed");
        ck_step(3);
        const auto after3 = ck_snap(rdram);
        require(ck_op(1).last == "restored", "restore before the multi-frame step did not succeed");
        ck_step(3);
        require(ck_snap(rdram) == after3, "the restored multi-frame step diverged");
        result = step::checkpoint_status();
        require(result.saves == 3 && result.restores == 6 && result.last == "restored" && result.present,
            "checkpoint counters do not match the operations performed");
        run.finish();
        require(!guest_failed.load() && !step::status().error[0], "checkpoint fixture failed");
        require(ck_events.size() == 9 && ck_events[0].rfind("checkpoint:", 0) == 0 &&
            ck_events[1] == "restore:" + ck_events[0].substr(11), "marker callbacks do not match the operations");
        ck_check_trace(run.trace, 3, 6);
        ck_keep(run, "checkpoint");
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

void checkpoint_refusals_case() {
    CkRun run;
    try {
        auto* rdram = run.rdram.data();
        auto baseline = ck_snap(rdram);
        // A refusal is read-only: it reports "refused", leaves the frontier paused and changes nothing.
        const auto refused = [&](int operation, const std::string& text) {
            const auto result = ck_op(operation);
            if (result.last != "refused" || result.error.find(text) == std::string::npos)
                throw std::runtime_error("expected refusal \"" + text + "\", got " + result.last + " \"" + result.error + "\"");
            require(ck_snap(rdram) == baseline, "a refused operation changed guest or native state");
            require(step::status().paused && !step::status().error[0], "a refused operation did not leave a clean pause");
        };
        refused(1, "restore refused: no checkpoint");
        refused(2, "restore refused: no checkpoint");
        ck_validate_refuse.store(true);
        refused(0, "checkpoint refused: fixture precondition");
        ck_validate_refuse.store(false);
        // A parked thread whose RDRAM blocked chain disagrees with its park record is not a verified park.
        auto* queue = TO_PTR(OSMesgQueue, ck_recv_queue);
        const auto head = queue->blocked_on_recv;
        queue->blocked_on_recv = 0;
        baseline = ck_snap(rdram);
        refused(0, "checkpoint refused: thread 31 park not verified");
        queue->blocked_on_recv = head;
        baseline = ck_snap(rdram);
        require(ck_op(0).last == "saved", "checkpoint at a clean frontier was refused");
        // A domain may refuse a restore it can no longer apply.
        ck_test_value.store(2);
        refused(1, "restore refused: domain ck_test refused: test value changed");
        ck_test_value.store(1);
        ck_validate_refuse.store(true);
        refused(1, "restore refused: fixture restore precondition");
        ck_validate_refuse.store(false);
        // A thread that was not in the checkpoint and parks at a deep, non-whitelisted site.
        ck_spawn_late.store(true);
        ck_step(1);
        baseline = ck_snap(rdram);
        refused(0, "checkpoint refused: thread 36 parked at non-whitelisted site 8003B1E0");
        refused(1, "restore refused: thread set differs: 1,2,31,32,33,36 vs 1,2,31,32,33");
        const auto status = step::checkpoint_status();
        require(status.saves == 1 && status.restores == 0 && status.operations == 9 && status.present,
            "refusals changed the save/restore counters");
        run.finish();
        require(!guest_failed.load() && !step::status().error[0], "checkpoint refusals fixture failed");
        ck_check_trace(run.trace, 1, 0);
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

// T6: quit arriving while a restore is rewinding threads must neither hang nor corrupt shutdown.
void checkpoint_quit_case() {
    CkRun run;
    try {
        require(ck_op(0).last == "saved", "checkpoint before the quit test did not succeed");
        ck_step(2);
        ck_quit_on_resume.store(true);
        require(step::request_restore(false), "restore request was rejected");
        until([] { return exited.load(); }, "the quit during restore did not reach the runtime");
        run.finish(); // join_thread_cleaner_thread returns only if no guest is stuck in the restore hand-off
        require(!guest_failed.load() && !step::status().error[0], "quit during restore was reported as a failure");
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

// T7: a thread whose dispatch never re-parks must fail the restore through the watchdog, not hang.
void checkpoint_watchdog_case() {
    CkRun run(200);
    try {
        require(ck_op(0).last == "saved", "checkpoint before the watchdog test did not succeed");
        ck_runaway.store(true);
        require(step::request_restore(false), "restore request was rejected");
        until([] { return exited.load(); }, "the restore watchdog did not stop the runtime");
        const std::string error = step::status().error;
        require(error.find("did not re-park") != std::string::npos && step::checkpoint_status().last == "failed",
            "the restore watchdog did not report the stuck thread");
        run.finish();
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

// The site-audit writer next to a checkpointing run: markers at the operations' frontiers, header patched to version 2,
// and the log's marker list identical to the trace's (the cross-check compare-restore.py performs).
void checkpoint_site_audit_case() {
    CkRun run(5000, true);
    try {
        require(ck_op(0).last == "saved", "checkpoint before the site-audit test did not succeed");
        ck_step(2);
        require(ck_op(1).last == "restored", "restore before the site-audit test did not succeed");
        ck_step(2);
        run.finish();
        require(!guest_failed.load() && !step::status().error[0], "site-audit checkpoint fixture failed");
        const auto lines = read_audit_lines(run.root / "site-audit.jsonl");
        std::string types;
        for (const auto& line : lines) types += line["type"].get<std::string>() + ",";
        if (types != "header,settle,marker,settle,marker,settle,settle,end,")
            throw std::runtime_error("site-audit record order is " + types);
        require(lines.front() == nlohmann::json({{"type", "header"}, {"format", "sk2-site-audit"}, {"version", 2},
            {"policy", "idle-frontier-v1"}, {"tick_vram", static_cast<std::uint32_t>(ck_out)}}),
            "a log with markers did not get header version 2");
        require(lines.back()["records"] == 4 && lines.back()["error"] == "" && lines.back().size() == 4,
            "markers changed the footer settle/record counts");
        for (std::size_t index = 0, seq = 0; index < lines.size(); ++index)
            if (lines[index]["type"] == "settle") require(lines[index]["seq"] == seq++, "a marker consumed a settle seq");
        std::vector<nlohmann::json> log_markers, trace_markers;
        for (const auto& line : lines) if (line["type"] == "marker") log_markers.push_back(line);
        {
            std::ifstream file(run.trace);
            std::string text;
            while (std::getline(file, text)) {
                const auto line = nlohmann::json::parse(text);
                if (line["type"] == "marker") trace_markers.push_back(line);
            }
        }
        require(log_markers.size() == 2 && log_markers == trace_markers &&
            log_markers[0]["event"] == "checkpoint" && log_markers[1]["event"] == "restore" &&
            log_markers[0]["completed"] == 0 && log_markers[1]["completed"] == 0,
            "the site-audit and trace marker lists differ");
        ck_keep(run, "site-audit");
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

// The product control path end to end: scripts/frame-step.py drives the sk2 control file of a checkpointing fixture.
struct ToolResult { int code = -1; std::string out, err; };
ToolResult ck_tool(const std::filesystem::path& script, const CkRun& run, const std::string& arguments) {
    const auto out = run.root / "tool.out", err = run.root / "tool.err";
    const std::string command = "python3 \"" + script.string() + "\" --control \"" + run.control.string() +
        "\" --status \"" + run.status.string() + "\" --timeout 10 " + arguments + " >\"" + out.string() + "\" 2>\"" +
        err.string() + "\"";
    const int raw = std::system(command.c_str());
    ToolResult result;
#ifdef _WIN32
    result.code = raw;
#else
    result.code = WIFEXITED(raw) ? WEXITSTATUS(raw) : -1;
#endif
    const auto read = [](const std::filesystem::path& path) {
        std::ifstream file(path);
        std::stringstream text;
        text << file.rdbuf();
        return text.str();
    };
    result.out = read(out);
    result.err = read(err);
    return result;
}
void checkpoint_control_case(const std::string& script_argument) {
    require(!script_argument.empty(), "--checkpoint-control needs the path of scripts/frame-step.py");
    const std::filesystem::path script(script_argument);
    CkRun run(5000, false, true);
    try {
        const auto ok = [&](const std::string& arguments) {
            const auto result = ck_tool(script, run, arguments);
            if (result.code != 0)
                throw std::runtime_error("frame-step.py " + arguments + " exited " + std::to_string(result.code) + ": " + result.err);
            return result;
        };
        const auto status = [&] { return nlohmann::json::parse(ok("status").out); };
        ok("step 2");
        ok("checkpoint");
        ok("step 3");
        ok("restore --verify-only");
        auto value = status();
        require(value["checkpoint"]["last"] == "verified" && value["checkpoint"]["last_sequence"] == value["sequence"] &&
            value["checkpoint"]["completed"] == 2 && value["completed"] == 5 && value["checkpoint"]["saves"] == 1 &&
            value["checkpoint"]["present"] == true, "frame-step.py verify-only did not read as verified for its sequence");
        ok("restore");
        value = status();
        require(value["checkpoint"]["last"] == "restored" && value["checkpoint"]["last_sequence"] == value["sequence"] &&
            value["checkpoint"]["restores"] == 1 && value["completed"] == 2 && value["mode"] == "paused",
            "frame-step.py restore did not read as restored at the checkpoint frontier");
        ok("step 3");
        ck_validate_refuse.store(true);
        const auto refused = ck_tool(script, run, "checkpoint");
        ck_validate_refuse.store(false);
        require(refused.code == 2 && refused.err.find("checkpoint refused: fixture precondition") != std::string::npos,
            "a refused checkpoint was not reported by frame-step.py with the runtime's text");
        value = status();
        require(value["checkpoint"]["last"] == "refused" && value["checkpoint"]["last_sequence"] == value["sequence"] &&
            value["checkpoint"]["saves"] == 1 && value["mode"] == "paused" && value["error"] == "",
            "a refusal changed the checkpoint counters or the frame-step mode");
        run.finish();
        require(!guest_failed.load(), "control-driven checkpoint fixture failed");
        ck_check_trace(run.trace, 1, 1);
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

// Hidden frames through the product control path (frame-step.py -> sk2 control file -> request_steps) on the checkpointing
// fixture. No renderer is attached here (tests/hidden_frames.cpp covers the gfx thread): this checks the control surface,
// the counters, `restore` then `step k --hidden k-1`, and that the hidden pass reaches the same frontiers BY VALUE as the
// visible pass (RDRAM hash, domain and park digests, counters) through the checkpoint trace comparison.
void checkpoint_hidden_case(const std::string& script_argument) {
    require(!script_argument.empty(), "--checkpoint-hidden needs the path of scripts/frame-step.py");
    const std::filesystem::path script(script_argument);
    CkRun run(5000, false, true);
    try {
        const auto ok = [&](const std::string& arguments) {
            const auto result = ck_tool(script, run, arguments);
            if (result.code != 0)
                throw std::runtime_error("frame-step.py " + arguments + " exited " + std::to_string(result.code) + ": " + result.err);
            return result;
        };
        const auto status = [&] { return nlohmann::json::parse(ok("status").out); };
        const auto before = status();
        require(before["hidden"]["frames"] == 0 && before["hidden"]["pending"] == 0 && before["renderer"]["render_to_ram"] == "disabled" &&
            before["renderer"]["guest_write_calls"] == 0, "initial hidden/renderer status");
        // Invalid requests are refused by the tool before anything is sent.
        require(ck_tool(script, run, "step 1 --hidden 2").code == 2, "--hidden above the count was not an input error");
        require(ck_tool(script, run, "step 2 --hidden -1").code == 2, "a negative --hidden was not an input error");
        require(status()["sequence"] == before["sequence"], "an invalid --hidden sent a command");
        ok("step 2");
        require(status()["hidden"]["frames"] == 0, "a visible step hid frames");
        ok("checkpoint");
        ok("step 4"); // pass A, visible
        ok("restore");
        require(status()["hidden"]["pending"] == 0, "restore left hidden frames pending");
        ok("step 4 --hidden 3"); // pass B: the first k-1 hidden, the last visible
        auto value = status();
        require(value["hidden"]["frames"] == 3 && value["completed"] == 6 && value["mode"] == "paused" && value["hidden"]["pending"] == 0 &&
            value["error"] == "", "step 4 --hidden 3 did not hide exactly three admitted frames");
        ok("step 2 --hidden 2"); // all hidden
        require(status()["hidden"]["frames"] == 5, "step 2 --hidden 2 did not hide two frames");
        ok("step 1");
        value = status();
        require(value["hidden"]["frames"] == 5 && value["completed"] == 9, "a following visible step changed the hidden count");
        run.finish();
        require(!guest_failed.load(), "hidden control-driven fixture failed");
        ck_check_trace(run.trace, 1, 1);
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

// FIX 2: the heap extent. A guest "allocates" past the old bound: the growth is captured; growth after the capture is
// undone by a restore (zero-filled beyond the captured extent, bound restored) and re-done identically; extents the
// core cannot trust (unaligned, outside RDRAM) and a byte just above the extent are refused with exact texts.
void checkpoint_heap_case() {
    CkRun run(5000, false, false, true);
    try {
        auto* rdram = run.rdram.data();
        const auto zero_between = [&](std::uint32_t from, std::uint32_t to) {
            for (std::uint32_t at = from; at < to; ++at) if (rdram[at - 0x80000000u]) return false;
            return true;
        };
        require(ck_heap_bound.load() == ck_heap_start + 0x100, "heap fixture did not start at its initial bound");
        // H1: growth past the initial one-page extent, then a capture.
        ck_heap_request.store(0x3000);
        ck_step(1);
        const std::uint32_t captured_bound = ck_heap_start + 0x100 + 0x3000; // extent end 0x80014000
        require(ck_heap_bound.load() == captured_bound && rdram[captured_bound - 1 - 0x80000000u] != 0,
            "the guest did not grow the heap");
        const auto at_capture = ck_snap(rdram);
        std::uint64_t capture_digest = 0, digest = 0;
        require(ckpt::domain_digest(rdram, "ck_heap", capture_digest), "the ck_heap domain refused a digest");
        auto result = ck_op(0);
        require(result.last == "saved" && result.rdram_hash == at_capture.hash, "the heap checkpoint was not saved");
        // Pass A: growth after the capture, past the captured extent end, then more frames at the same granularity.
        ck_heap_request.store(0x2000);
        ck_step(1);
        const std::uint32_t grown_bound = captured_bound + 0x2000; // extent end 0x80016000
        require(ck_heap_bound.load() == grown_bound && !zero_between(0x80014000u, 0x80015000u),
            "the growth after the capture did not reach beyond the captured extent");
        const auto a1 = ck_snap(rdram);
        ck_step(2);
        const auto a2 = ck_snap(rdram);
        require(a1.hash != at_capture.hash && a2.hash != a1.hash, "heap growth did not change the RDRAM hash");
        // Restore: everything written after the capture is gone, including beyond the captured extent; the bound is back.
        result = ck_op(1);
        require(result.last == "restored" && result.error.empty(), "the heap restore did not succeed");
        require(ck_snap(rdram) == at_capture && ck_heap_bound.load() == captured_bound,
            "restore did not return to the captured heap state");
        require(zero_between(captured_bound, 0x80016000u), "restore did not zero the heap growth of the abandoned branch");
        require(ckpt::domain_digest(rdram, "ck_heap", digest) && digest == capture_digest, "the ck_heap domain was not restored");
        // Pass B: the same growth at the same step granularity reproduces pass A frontier by frontier.
        ck_heap_request.store(0x2000);
        ck_step(1);
        require(ck_snap(rdram) == a1 && ck_heap_bound.load() == grown_bound, "the re-done growth diverged from the first pass");
        ck_step(2);
        require(ck_snap(rdram) == a2, "the restored heap branch diverged from the first pass");
        // H3: refusals. Each leaves the game paused with RDRAM and domains unchanged.
        const auto refused = [&](std::atomic<bool>* flag, int operation, const std::string& text) {
            const auto before = ck_snap(rdram);
            if (flag) flag->store(true);
            const auto outcome = ck_op(operation);
            if (flag) flag->store(false);
            if (outcome.last != "refused" || outcome.error != text)
                throw std::runtime_error("expected refusal \"" + text + "\", got " + outcome.last + " \"" + outcome.error + "\"");
            require(ck_snap(rdram) == before && step::status().paused && !step::status().error[0],
                "a refused heap operation changed state or left the pause");
        };
        const std::uint32_t extent_end = (ck_heap_bound.load() + 0xFFFu) & ~0xFFFu; // 0x80016000
        // A non-zero byte right above the extent is what the verify scan exists to find ...
        rdram[extent_end + 5 - 0x80000000u] = 0x5A;
        refused(nullptr, 0, "checkpoint refused: RDRAM written outside captured extent at 0x80016000");
        rdram[extent_end + 5 - 0x80000000u] = 0;
        // ... while the last byte inside the extent is captured, not refused, and restored.
        rdram[extent_end - 1 - 0x80000000u] = 0x5A;
        ck_step(1); // a frontier that includes the byte
        require(ck_op(0).last == "saved", "a byte in the last page of the extent was refused");
        rdram[extent_end - 1 - 0x80000000u] = 0;
        require(ck_op(1).last == "restored" && rdram[extent_end - 1 - 0x80000000u] == 0x5A,
            "the last byte of the extent was not captured and restored");
        // Extents that are not page aligned, or that leave RDRAM, are refused by capture and by restore.
        refused(&ck_heap_unaligned, 0, "checkpoint refused: extents must be page aligned (extent at 0x80010000, size 0x6008)");
        refused(&ck_heap_unaligned, 1, "restore refused: extents must be page aligned (extent at 0x80010000, size 0x6008)");
        refused(&ck_heap_outside, 0, "checkpoint refused: extent at 0x80010000, size 0x20000 lies outside RDRAM");
        refused(&ck_heap_outside, 1, "restore refused: extent at 0x80010000, size 0x20000 lies outside RDRAM");
        run.finish();
        require(!guest_failed.load() && !step::status().error[0], "the heap fixture failed");
        ck_check_trace(run.trace, 2, 2);
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

// ---- Counter rewind (--checkpoint-counters) -------------------------------------------------------------------------
// Everything a determinism log carries about a delivery except `correlation` (one global atomic that native threads race
// on) and `drain` (it counts idle's empty polls at paused frontiers): a branch re-stepped after a restore must equal the
// first pass in all of it, `request` and `os_call` included, by value and not merely up to a constant offset.
std::string ck_delivery_difference(const MessageDelivery& a, const MessageDelivery& b) {
#define CK_DIFF(field) \
    if (!(a.field == b.field)) \
        return std::string(#field " ") + std::to_string(static_cast<std::int64_t>(a.field)) + " vs " + \
            std::to_string(static_cast<std::int64_t>(b.field))
    CK_DIFF(source); CK_DIFF(producer.role); CK_DIFF(producer.thread); CK_DIFF(producer.generation);
    CK_DIFF(request); CK_DIFF(attempt); CK_DIFF(enqueued_generation); CK_DIFF(registration_generation);
    CK_DIFF(task_id); CK_DIFF(task_address); CK_DIFF(task_type); CK_DIFF(task_data);
    CK_DIFF(queue); CK_DIFF(queue_generation); CK_DIFF(message); CK_DIFF(jam); CK_DIFF(requeue);
    CK_DIFF(outcome); CK_DIFF(context); CK_DIFF(consumer.role); CK_DIFF(consumer.thread); CK_DIFF(consumer.generation);
    CK_DIFF(os_call); CK_DIFF(registry_overflow);
#undef CK_DIFF
    return {};
}
std::string ck_branch_difference(const std::vector<MessageDelivery>& first, const std::vector<MessageDelivery>& second) {
    if (first.size() != second.size())
        return "the branches delivered " + std::to_string(first.size()) + " and " + std::to_string(second.size()) + " messages";
    for (std::size_t index = 0; index < first.size(); ++index) {
        const auto difference = ck_delivery_difference(first[index], second[index]);
        if (!difference.empty()) return "delivery " + std::to_string(index) + ": " + difference;
    }
    return {};
}
std::uint64_t ck_max_request(const std::vector<MessageDelivery>& branch, MessageProducerRole role) {
    std::uint64_t result = 0;
    for (const auto& delivery : branch) if (delivery.producer.role == role) result = std::max(result, delivery.request);
    return result;
}

void checkpoint_counters_case() {
    CkRun run(5000, false, false, false, true);
    try {
        auto* rdram = run.rdram.data();
        std::size_t saves = 0, restores = 0;
        const auto frames = [&](unsigned count) {
            const auto first = delivery_count;
            for (unsigned index = 0; index < count; ++index) ck_step(1);
            return std::vector<MessageDelivery>(deliveries.begin() + first, deliveries.begin() + delivery_count);
        };
        const auto save = [&] {
            require(ck_op(0).last == "saved", "the checkpoint was refused");
            ++saves;
        };
        const auto restore = [&] {
            const auto before = delivery_count;
            require(ck_op(1).last == "restored", "the restore was refused");
            ++restores;
            require(delivery_count == before, "a restore delivered messages");
        };
        const auto same = [&](const std::vector<MessageDelivery>& first, const std::vector<MessageDelivery>& second, const char* what) {
            const auto difference = ck_branch_difference(first, second);
            if (!difference.empty()) throw std::runtime_error(std::string(what) + ": " + difference);
        };
        // Pass A from frontier 0 (main at its admission gate), then the same frames again after each restore.
        const auto s0 = ck_snap(rdram);
        save();
        const auto a0 = frames(8);
        require(ck_max_request(a0, MessageProducerRole::sp_task) == 8 && ck_max_request(a0, MessageProducerRole::gfx) == 16 &&
            ck_max_request(a0, MessageProducerRole::vi) >= 6 && ck_max_request(a0, MessageProducerRole::guest) >= 16,
            "the counter fixture did not exercise every producer kind");
        std::uint64_t highest_call = 0;
        for (const auto& delivery : a0) highest_call = std::max(highest_call, delivery.os_call);
        require(highest_call >= 20, "the counter fixture produced no OS call numbering to rewind");
        restore();
        require(ck_snap(rdram) == s0, "restore did not return to frontier 0");
        const auto b0 = frames(8);
        same(a0, b0, "restore at frontier 0");
        restore();
        same(a0, frames(8), "second restore at frontier 0");
        // Checkpoint a frontier where every guest is parked in a receive, a send or the admission gate.
        for (unsigned index = 0; index < 3; ++index) ck_step(1);
        const auto s3 = ck_snap(rdram);
        save();
        const auto a3 = frames(10);
        restore();
        require(ck_snap(rdram) == s3, "restore did not return to the second checkpoint");
        same(a3, frames(10), "restore after ten frames");
        restore();
        same(a3, frames(10), "second restore after ten frames");
        // Checkpoint right after a restore (the real round trip does): the re-parked threads carry the re-executed calls'
        // numbering, and the branch must still equal the original one.
        restore();
        save();
        const auto a5 = frames(6);
        same(std::vector<MessageDelivery>(a3.begin(), a3.begin() + a5.size()), a5, "checkpoint taken directly after a restore");
        restore();
        same(a5, frames(6), "restore of the checkpoint taken after a restore");
        // The comparison catches a counter that was not rewound: each single-field skew of the second pass is reported.
        const auto detects = [&](const char* what, const auto& skew) {
            auto copy = b0;
            skew(copy);
            require(!ck_branch_difference(a0, copy).empty(), what);
        };
        const auto first_of = [](std::vector<MessageDelivery>& branch, MessageProducerRole role) -> MessageDelivery& {
            for (auto& delivery : branch) if (delivery.producer.role == role) return delivery;
            throw std::runtime_error("the branch has no delivery of that producer kind");
        };
        detects("an SP-task request skew went unnoticed", [&](auto& copy) { ++first_of(copy, MessageProducerRole::sp_task).request; });
        detects("a gfx request skew went unnoticed", [&](auto& copy) { ++first_of(copy, MessageProducerRole::gfx).request; });
        detects("a canonical VI request skew went unnoticed", [&](auto& copy) { ++first_of(copy, MessageProducerRole::vi).request; });
        detects("a guest request skew went unnoticed", [&](auto& copy) { ++first_of(copy, MessageProducerRole::guest).request; });
        detects("a guest OS-call skew went unnoticed", [&](auto& copy) {
            for (auto& delivery : copy) if (delivery.consumer.role == MessageProducerRole::guest && delivery.os_call) { ++delivery.os_call; return; }
            throw std::runtime_error("the branch has no guest OS call");
        });
        detects("a dropped delivery went unnoticed", [](auto& copy) { copy.erase(copy.begin()); });
        detects("a repeated delivery went unnoticed", [](auto& copy) { copy.push_back(copy.back()); });
        detects("a thread generation difference went unnoticed", [&](auto& copy) { ++first_of(copy, MessageProducerRole::guest).producer.generation; });
        run.finish();
        require(!guest_failed.load() && !step::status().error[0], "the counter fixture failed");
        require(saves == 3 && restores == 6, "the counter fixture performed an unexpected number of operations");
        ck_check_trace(run.trace, saves, restores);
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

// ---- Speculative input override (--checkpoint-override): Gate H in miniature, through the product control path ----------
// Frame f's pads are constant within blocks of 8 frames, so a constant override can equal the tape's own values.
sk2::input::Frame ck_tape_frame(std::uint64_t f) {
    sk2::input::Frame frame;
    frame.fresh = true;
    frame.present_mask = frame.connected_mask = 0xF;
    const int block = static_cast<int>(f / 8);
    for (int pad = 0; pad < 4; ++pad) {
        frame.pads[pad].buttons = static_cast<std::uint16_t>(0x100 * (block + 1) + pad);
        frame.pads[pad].x = static_cast<std::int8_t>(5 * block + pad - 15);
        frame.pads[pad].y = static_cast<std::int8_t>(3 * block - 4 * pad);
    }
    return frame;
}

void checkpoint_override_case(const std::string& script_argument) {
    require(!script_argument.empty(), "--checkpoint-override needs the path of scripts/frame-step.py");
    const std::filesystem::path script(script_argument);
    constexpr std::uint64_t tape_frames = 40, first_step = 6, window = 8, override_first = 8, override_count = 4;
    const auto tape = std::filesystem::temp_directory_path() /
        ("sk2-override-tape-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin");
    sk2::input::Identity identity;
    identity.rom_hash = "rom";
    identity.mods_hash = "mods";
    identity.build_hash = "build";
    identity.build_version = "test";
    identity.initial_save_hash = "save";
    identity.initial_save_size = 512;
    require(sk2::input::start_record(tape, identity, 0), "cannot record the override fixture tape");
    for (std::uint64_t f = 0; f < tape_frames; ++f) {
        auto frame = ck_tape_frame(f);
        require(sk2::input::exchange(static_cast<std::uint16_t>(f), frame) == sk2::input::Status::ready, "tape record failed");
    }
    sk2::input::stop();
    require(sk2::input::result().ok, "the fixture tape did not finalize");
    const auto recorded_hash = sk2::input::result().content_hash;
    require(sk2::input::start_replay(tape, identity, false, 0), "cannot replay the override fixture tape");
    ck_input_mode = true;
    CkRun run(5000, false, true);
    try {
        auto* rdram = run.rdram.data();
        const auto ok = [&](const std::string& arguments) {
            const auto result = ck_tool(script, run, arguments);
            if (result.code != 0)
                throw std::runtime_error("frame-step.py " + arguments + " exited " + std::to_string(result.code) + ": " + result.err);
            return result;
        };
        const auto status = [&] { return nlohmann::json::parse(ok("status").out); };
        const auto refused = [&](const std::string& arguments, const char* text) {
            const auto result = ck_tool(script, run, arguments);
            if (result.code != 2 || result.err.find(text) == std::string::npos)
                throw std::runtime_error("expected frame-step.py " + arguments + " to be refused with \"" + text + "\", got " +
                                         std::to_string(result.code) + " " + result.err);
        };
        const auto run_window = [&] {
            std::array<CkSnap, window> snaps;
            for (auto& snap : snaps) { ok("step 1"); snap = ck_snap(rdram); }
            return snaps;
        };
        const auto pads_text = [](std::uint64_t f) { // the tape's own pad values of frame f as --pad arguments
            std::string text;
            const auto frame = ck_tape_frame(f);
            for (int pad = 0; pad < 4; ++pad)
                text += " --pad " + std::to_string(pad) + " " + std::to_string(frame.pads[pad].buttons) + " " +
                        std::to_string(frame.pads[pad].x) + " " + std::to_string(frame.pads[pad].y);
            return text;
        };
        ok("step " + std::to_string(first_step));
        require(sk2::input::replay_cursor() == first_step, "the tape cursor is not the checkpointed frame");
        ok("checkpoint");
        // REF: the straight run over the window.
        const auto reference = run_window();
        require(sk2::input::replay_cursor() == first_step + window && sk2::input::override_applied() == 0, "reference accounting");
        // The tape is only ever moved back by the domain's replay_seek: the restore returns the cursor.
        ok("restore");
        require(sk2::input::replay_cursor() == first_step, "restore did not seek the tape cursor back");
        require(status()["input_override"]["ranges"].empty() && status()["input_override"]["enabled"] == true,
            "an override was present before any was set");
        // Refusals (nothing is stored): history, past the tape, empty request.
        refused("override 2 2 --neutral", "lies in applied history");
        refused("override " + std::to_string(tape_frames - 1) + " 5 --neutral", "extends past the end of the tape");
        // Abandoned branch: a misprediction (all pads neutral) for frames 8..11.
        ok("override " + std::to_string(override_first) + " " + std::to_string(override_count) + " --neutral");
        refused("override 10 2 --neutral", "overlaps an active override");
        auto value = status();
        const auto neutral_pad = nlohmann::json({{"buttons", 0}, {"x", 0}, {"y", 0}});
        require(value["input_override"]["ranges"] == nlohmann::json::array({nlohmann::json({{"first", override_first},
            {"count", override_count}, {"pads", nlohmann::json::array({neutral_pad, neutral_pad, neutral_pad, neutral_pad})}})}),
            "the status does not list the override range");
        const auto abandoned = run_window();
        require(sk2::input::override_applied() == override_count, "the override was not applied exactly on its frames");
        // Frames 6 and 7 precede the range (completed 7, 8); frame 8 is the first overridden one (completed 9).
        require(abandoned[0] == reference[0] && abandoned[1] == reference[1], "the abandoned branch differs before the override");
        require(!(abandoned[2] == reference[2]) && !(abandoned[window - 1] == reference[window - 1]),
            "the abandoned branch did not diverge from the reference (a vacuous test)");
        // The cursor accounts for every consumed record, override or not.
        require(sk2::input::replay_cursor() == first_step + window, "an overridden frame did not consume its tape record");
        // A checkpoint is refused once an override has been applied; a refusal is read-only.
        refused("checkpoint", "an input override has already been applied from frame 8");
        // Correction: restore (seek), clear explicitly, re-step with the tape's true input.
        ok("restore");
        require(sk2::input::replay_cursor() == first_step, "restore did not seek the tape cursor back");
        value = status();
        require(!value["input_override"]["ranges"].empty() && value["input_override"]["applied_frames"] == override_count,
            "a restore cleared the override or rewound its counter (it must do neither)");
        ok("override-clear");
        value = status();
        require(value["input_override"]["ranges"].empty() && value["input_override"]["applied_frames"] == override_count,
            "override-clear left a range or changed the applied count");
        const auto corrected = run_window();
        for (std::size_t index = 0; index < window; ++index)
            require(corrected[index] == reference[index], "the corrected branch differs from the reference");
        // Control: overriding with the tape's own values (frame 8's block) is a no-op by value.
        ok("restore");
        ok("override " + std::to_string(override_first) + " " + std::to_string(override_count) + pads_text(override_first));
        ok("checkpoint"); // an override that starts at or after the cursor is future: it does not block a checkpoint
        const auto control = run_window();
        for (std::size_t index = 0; index < window; ++index)
            require(control[index] == reference[index], "overriding with the tape's own values changed the result");
        require(sk2::input::override_applied() == 2 * override_count, "the control override was not applied on its frames");
        ok("restore");
        ok("override-clear");
        // A partial override keeps the other pads: only pad 0 neutral still diverges, and `null` pads keep the tape's.
        ok("override " + std::to_string(override_first) + " 1 --pad 0 0 0 0");
        const auto partial = run_window();
        require(!(partial[window - 1] == reference[window - 1]), "a one-pad override did not change the guest state");
        ok("restore");
        ok("override-clear");
        run.finish();
        require(!guest_failed.load() && !step::status().error[0], "override fixture failed");
        sk2::input::stop();
        require(sk2::input::result().frames == tape_frames && sk2::input::result().content_hash == recorded_hash,
            "the tape record count or hash changed under overrides");
    } catch (...) {
        run.abort();
        sk2::input::stop();
        std::filesystem::remove(tape);
        throw;
    }
    std::filesystem::remove(tape);
    run.cleanup();
}

// ---- Timing (--checkpoint-timing, --checkpoint-lean): the file's shape and what lean mode skips ----------------------
void checkpoint_timing_case(bool lean) {
    ck_lean = lean;
    ck_timing_path = std::filesystem::temp_directory_path() /
        ("sk2-timing-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".jsonl");
    const auto path = ck_timing_path;
    CkRun run;
    try {
        auto* rdram = run.rdram.data();
        ck_step(2);
        auto result = ck_op(0);
        require(result.last == "saved" && result.present && (lean ? result.rdram_hash == 0 : result.rdram_hash != 0),
            "the checkpoint status does not follow lean mode");
        ck_step(3);
        result = ck_op(2); // verify-only restore
        if (lean) require(result.last == "refused" && result.error.find("lean mode") != std::string::npos,
            "lean mode did not refuse verify-only");
        else require(result.last == "verified", "verify-only failed");
        const auto before = ck_snap(rdram);
        result = ck_op(1);
        require(result.last == "restored" && result.error.empty(), "restore failed");
        require(!(ck_snap(rdram) == before), "the restore changed nothing");
        ck_step(1);
        ck_validate_refuse.store(true);
        result = ck_op(0);
        ck_validate_refuse.store(false);
        require(result.last == "refused", "the refused checkpoint was not refused");
        run.finish();
        require(!guest_failed.load() && !step::status().error[0], "timing fixture failed");

        std::vector<nlohmann::json> lines;
        {
            std::ifstream file(path);
            std::string text;
            while (std::getline(file, text)) {
                auto line = nlohmann::json::parse(text, nullptr, false);
                require(line.is_object() && line.contains("type"), "a timing line is not a typed JSON object");
                lines.push_back(std::move(line));
            }
        }
        require(lines.size() > 3, "the timing file is nearly empty");
        require(lines.front() == nlohmann::json({{"type", "header"}, {"format", "sk2-checkpoint-timing"}, {"version", 2},
            {"clock", "steady_clock_ns"}, {"lean", lean}, {"trace", !lean}, {"verify_extent", true}}), "timing header shape");
        require(lines.back() == nlohmann::json({{"type", "end"}, {"lines", lines.size() - 2}}), "timing footer shape");
        const auto number = [](const nlohmann::json& line, const char* key) {
            if (!line.contains(key) || !line[key].is_number_unsigned())
                throw std::runtime_error(std::string("timing line lacks unsigned ") + key + ": " + line.dump());
            return line[key].get<std::uint64_t>();
        };
        const auto phases_within_total = [&](const nlohmann::json& line, std::initializer_list<const char*> keys) {
            std::uint64_t sum = 0;
            for (const auto* key : keys) sum += number(line, key);
            require(sum <= number(line, "total_ns"), "the phases of a timing line exceed its total");
        };
        std::size_t saved = 0, refused = 0, restored = 0, verified = 0, frames = 0, settles = 0, settle_frames = 0;
        for (std::size_t index = 1; index + 1 < lines.size(); ++index) {
            const auto& line = lines[index];
            const std::string type = line["type"];
            if (type == "checkpoint") {
                require(line["lean"] == lean && line.size() == 15, "checkpoint timing line shape");
                phases_within_total(line, {"validation_ns", "domain_save_ns", "extent_check_ns", "verify_extent_ns", "thread_save_ns",
                    "memcpy_ns", "hash_ns", "log_ns"});
                if (line["result"] == "saved") {
                    ++saved;
                    require(number(line, "memcpy_bytes") == 0x20000 && number(line, "verify_extent_ns") > 0 &&
                        number(line, "memcpy_ns") > 0 && number(line, "domain_save_ns") > 0, "a saved checkpoint line lacks its phases");
                } else { require(line["result"] == "refused", "checkpoint result"); ++refused; }
            } else if (type == "restore") {
                ++restored;
                require(line["lean"] == lean && line["result"] == "restored" && line["threads"].is_array(), "restore timing line shape");
                phases_within_total(line, {"validation_ns", "marker_ns", "memcpy_ns", "zero_ns", "domain_restore_ns", "thread_rewind_ns",
                    "verify_park_ns", "verify_domain_ns", "verify_hash_ns", "log_ns"});
                require(number(line, "memcpy_bytes") == 0x20000 && number(line, "zero_bytes") == 0, "restore byte counts");
                std::set<int> ids;
                std::uint64_t threads_ns = 0;
                for (const auto& entry : line["threads"]) { ids.insert(entry["id"].get<int>()); threads_ns += number(entry, "ns"); }
                require(ids == std::set<int>({2, 31, 32, 33}) && threads_ns <= number(line, "thread_rewind_ns"), "restore per-thread timing");
                // Lean skips exactly the RDRAM hash comparison; the other verifications still run.
                require(lean ? number(line, "verify_hash_ns") == 0 : number(line, "verify_hash_ns") > 0, "lean/verify hash timing");
                require(number(line, "verify_domain_ns") > 0, "the domain digest comparison was skipped");
            } else if (type == "verify") {
                ++verified;
                require(!lean, "a verify-only operation ran in lean mode");
                phases_within_total(line, {"domain_ns", "hash_ns", "park_ns"});
            } else if (type == "frame") {
                ++frames;
                require(line.size() == 5 && number(line, "completed") > 0 && line["hidden"] == false, "frame timing line shape");
                number(line, "admit_to_complete_ns");
                number(line, "gap_before_ns");
            } else if (type == "settle") {
                ++settles;
                settle_frames += number(line, "frames");
                require(line.size() == 16 && number(line, "frames") > 0 && number(line, "render_ns") == 0 && number(line, "render_calls") == 0 &&
                    number(line, "hidden_frames") == 0 && number(line, "visible_frames") == number(line, "frames") &&
                    number(line, "render_hidden_ns") == 0 && number(line, "skipped_display_lists") == 0 &&
                    number(line, "request_to_settle_ns") >= number(line, "admit_to_settle_ns") &&
                    number(line, "admit_to_settle_ns") >= number(line, "complete_to_settle_ns"), "settle timing line shape");
                number(line, "frontier_hook_ns");
                number(line, "observer_ns");
            } else throw std::runtime_error("unknown timing line type " + type);
        }
        require(saved == 1 && refused == 1 && restored == 1 && verified == (lean ? 0u : 1u), "timing operation counts");
        require(frames == 6 && settles == 3 && settle_frames == 6, "timing step counts");
    } catch (...) { run.abort(); std::filesystem::remove(path); throw; }
    std::filesystem::remove(path);
    run.cleanup();
}

// The sk2 control protocol for checkpoint/restore, without the runtime: exact rejection texts and status shape.
void checkpoint_protocol_case() {
    const auto root = std::filesystem::temp_directory_path() /
        ("sk2-checkpoint-protocol-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(root);
    const auto command = root / "command.json", status = root / "status.json";
    environment("SK2_FRAME_STEP", "1");
    environment("SK2_FRAME_STEP_CONTROL", command.string());
    environment("SK2_FRAME_STEP_STATUS", status.string());
    environment("SK2_SITE_AUDIT_LOG", "");
    const auto send = [&](const char* text) {
        const auto temporary = root / "command.tmp";
        { std::ofstream file(temporary); file << text; }
#ifdef _WIN32
        std::filesystem::remove(command);
#endif
        std::filesystem::rename(temporary, command);
    };
    const auto answered = [&](std::uint64_t sequence) {
        nlohmann::json snapshot;
        until([&] {
            std::ifstream file(status);
            snapshot = nlohmann::json::parse(file, nullptr, false);
            return snapshot.is_object() && snapshot["sequence"] == sequence;
        }, "command was not acknowledged");
        return snapshot;
    };
    const auto rejected = [&](std::uint64_t sequence, const char* text, const char* message) {
        const auto value = answered(sequence);
        require(value["accepted"] == false && value["error"] == text, message);
    };
    try {
        sk2::frame_step::start();
        send("{\"sequence\":1,\"command\":\"checkpoint\"}");
        rejected(1, "checkpoint requires SK2_CHECKPOINT=1", "checkpoint was accepted without SK2_CHECKPOINT");
        const auto value = answered(1);
        require(value.contains("checkpoint") && value["checkpoint"] ==
            nlohmann::json({{"present", false}, {"completed", 0}, {"logical_vis", 0}, {"rdram_hash", "0000000000000000"},
                            {"saves", 0}, {"restores", 0}, {"last", "none"}, {"last_sequence", 0}, {"error", ""},
                            {"diff", nlohmann::json::array()}, {"lean", false}}), "the checkpoint status object is not the contracted shape");
        require(value.contains("input_override") && value["input_override"] ==
            nlohmann::json({{"enabled", false}, {"ranges", nlohmann::json::array()}, {"applied_frames", 0}}),
            "the input_override status object is not the contracted shape");
        require(value.contains("hidden") && value["hidden"] ==
            nlohmann::json({{"frames", 0}, {"display_lists_skipped", 0}, {"display_lists_rendered_anyway", 0},
                            {"screen_updates_skipped", 0}, {"audio_buffers_muted", 0}, {"pending", 0}}),
            "the hidden status object is not the contracted shape");
        require(value.contains("renderer") && value["renderer"] ==
            nlohmann::json({{"render_to_ram", "disabled"}, {"guest_write_calls", 0}, {"guest_write_bytes", 0}}),
            "the renderer status object is not the contracted shape (render-to-RAM is off in step mode)");
        ckpt::Config config;
        config.extents = ck_extents;
        config.address_limit = 0x20000;
        config.site_allowed = ck_site_allowed;
        ckpt::enable(config);
        send("{\"sequence\":2,\"command\":\"restore\",\"verify_only\":\"yes\"}");
        rejected(2, "verify_only is a boolean option of restore", "a non-boolean verify_only was accepted");
        send("{\"sequence\":3,\"command\":\"checkpoint\",\"verify_only\":true}");
        rejected(3, "verify_only is a boolean option of restore", "verify_only was accepted on a checkpoint");
        send("{\"sequence\":4,\"command\":\"checkpoint\"}");
        rejected(4, "checkpoint requires paused mode", "a booting checkpoint was accepted");
        send("{\"sequence\":5,\"command\":\"restore\",\"verify_only\":true}");
        rejected(5, "restore requires paused mode", "a booting restore was accepted");
        send("{\"sequence\":6,\"command\":\"restore\"}");
        rejected(6, "restore requires paused mode", "a booting restore was accepted");
        send("{\"sequence\":7,\"command\":\"step\",\"count\":3,\"hidden\":4}");
        rejected(7, "step hidden must not exceed count", "a hidden count above the step count was accepted");
        send("{\"sequence\":8,\"command\":\"step\",\"count\":3,\"hidden\":\"x\"}");
        rejected(8, "step hidden must be an unsigned integer", "a non-integer hidden count was accepted");
        send("{\"sequence\":9,\"command\":\"step\",\"count\":3,\"hidden\":-1}");
        rejected(9, "step hidden must be an unsigned integer", "a negative hidden count was accepted");
        send("{\"sequence\":10,\"command\":\"step\",\"count\":3,\"hidden\":1}");
        rejected(10, "step requires paused mode and count in 1..1000000", "a booting hidden step was accepted");
        require(answered(10)["checkpoint"]["last_sequence"] == 0, "a rejected command was reported as an operation result");
        sk2::frame_step::stop();
        std::filesystem::remove_all(root);
    } catch (...) { sk2::frame_step::stop(); std::filesystem::remove_all(root); throw; }
}

// ---- Rollback session, stages S0-S2 (--checkpoint-ring, --rollback-session, --rollback-refusals, --rollback-control) ------
// One runtime per process: every run is a child process of its parent case (the --hidden-frames pattern). Children write what
// they observed to a result file; the parent compares by value.
std::string rb_self;
constexpr std::uint64_t rb_frames = 40;
template<class Predicate> void until_for(std::chrono::milliseconds limit, Predicate predicate, const char* message) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error(message);
        std::this_thread::sleep_for(1ms);
    }
}
struct RbExec { int code = -1; std::string output; };
RbExec rb_exec(const std::string& arguments, const std::filesystem::path& log) {
    const std::string command = "\"" + rb_self + "\" " + arguments + " >\"" + log.string() + "\" 2>&1";
    const int raw = std::system(command.c_str());
    RbExec result;
#ifdef _WIN32
    result.code = raw;
#else
    result.code = WIFEXITED(raw) ? WEXITSTATUS(raw) : -1;
#endif
    std::ifstream file(log);
    std::stringstream text;
    text << file.rdbuf();
    result.output = text.str();
    return result;
}
const sk2::input::Identity& rb_identity() {
    static const sk2::input::Identity identity = [] {
        sk2::input::Identity value;
        value.rom_hash = "rom";
        value.mods_hash = "mods";
        value.build_hash = "build";
        value.build_version = "test";
        value.initial_save_hash = "save";
        value.initial_save_size = 512;
        return value;
    }();
    return identity;
}
bool rb_same(const sk2::input::Frame& a, const sk2::input::Frame& b) {
    if (a.fresh != b.fresh || a.present_mask != b.present_mask || a.connected_mask != b.connected_mask) return false;
    for (std::size_t pad = 0; pad < a.pads.size(); ++pad)
        if (a.pads[pad].buttons != b.pads[pad].buttons || a.pads[pad].x != b.pads[pad].x ||
            a.pads[pad].y != b.pads[pad].y || a.pads[pad].error != b.pads[pad].error) return false;
    return true;
}
// Per-pad patterns: the Story tape mirrors one bundle on all four pads, which would hide per-pad bugs; these never do.
// "multi": pad p holds each value for {4,3,6,5}[p] frames (values distinct per pad and per hold, so the pads mispredict at
//   different frames), fresh=false one frame in seven and a nonzero errno byte on one pad of one frame (frame-level fields);
// "flip": every pad changes every frame; "flat": constant per pad, different on each pad.
sk2::input::Frame rb_frame(const std::string& pattern, std::uint64_t f) {
    static constexpr std::uint64_t hold[4] = {4, 3, 6, 5};
    sk2::input::Frame frame;
    frame.fresh = pattern == "multi" ? f % 7 != 3 : f != 0;
    frame.present_mask = frame.connected_mask = 0xF;
    for (unsigned pad = 0; pad < 4; ++pad) {
        const std::uint64_t block = pattern == "flip" ? f : pattern == "flat" ? 0 : f / hold[pad];
        frame.pads[pad].buttons = static_cast<std::uint16_t>(0x1000 * (pad + 1) + 0x10 * (block + 1) + pad);
        frame.pads[pad].x = static_cast<std::int8_t>(7 * block + 11 * pad - 30);
        frame.pads[pad].y = static_cast<std::int8_t>(3 * block - 9 * pad + 20);
    }
    if (pattern == "multi" && f == 17) frame.pads[2].error = 1;
    return frame;
}
std::string rb_script; // scripts/make-input-tape.py
// The fixture tapes are authored by the tool, not by the recorder: the tool's format is what a real multiplayer run will use.
void rb_author_tape(const std::filesystem::path& path, const std::string& pattern) {
    require(!rb_script.empty(), "the rollback fixtures need the path of scripts/make-input-tape.py");
    nlohmann::json frames = nlohmann::json::array();
    for (std::uint64_t f = 0; f < rb_frames; ++f) {
        const auto frame = rb_frame(pattern, f);
        nlohmann::json pads = nlohmann::json::array();
        for (const auto& pad : frame.pads)
            pads.push_back({{"buttons", pad.buttons}, {"x", pad.x}, {"y", pad.y}, {"error", pad.error}});
        frames.push_back({{"fresh", frame.fresh}, {"present", frame.present_mask}, {"connected", frame.connected_mask}, {"pads", pads}});
    }
    auto json_path = path;
    json_path += ".json";
    { std::ofstream out(json_path); out << nlohmann::json{{"frames", frames}}.dump(); }
    const auto& id = rb_identity();
    const std::string command = "python3 \"" + rb_script + "\" author --output \"" + path.string() + "\" --frames \"" + json_path.string() +
        "\" --rom-hash " + id.rom_hash + " --mods-hash " + id.mods_hash + " --build-hash " + id.build_hash + " --build-version " +
        id.build_version + " --save-hash " + id.initial_save_hash + " --save-size " + std::to_string(id.initial_save_size) +
        " >\"" + path.string() + ".log\" 2>&1";
    require(std::system(command.c_str()) == 0, "scripts/make-input-tape.py could not author the fixture tape");
}
void rb_write_tape(const std::filesystem::path& path, const std::string& pattern) {
    require(sk2::input::start_record(path, rb_identity(), 0), "cannot record a rollback fixture tape");
    for (std::uint64_t f = 0; f < rb_frames; ++f) {
        auto frame = rb_frame(pattern, f);
        require(sk2::input::exchange(static_cast<std::uint16_t>(f), frame) == sk2::input::Status::ready, "tape record failed");
    }
    sk2::input::stop();
    require(sk2::input::result().ok, "a rollback fixture tape did not finalize");
}

// ---- S0: the checkpoint ring ---------------------------------------------------------------------------------------------
// A script run by an ultramodern session hook (on the idle guest, at settled frontiers) straight against ckpt::ring.
std::atomic<bool> rb_ring_active{false}, rb_ring_done{false};
int rb_ring_phase = 0;
std::array<CkSnap, 12> rb_ring_snaps{};
// A slot's first fill sizes its domain blobs (the message-queue blob is ~96 KiB); every later use of a slot reuses them in
// place, so after the five warm-up fills a ring operation allocates nothing of that size.
bool rb_ring_op(const std::function<bool()>& operation, bool enforce = true) {
    allocations = 0;
    largest_allocation = 0;
    count_allocations = true;
    const bool result = operation();
    count_allocations = false;
    if (enforce && largest_allocation >= 65536)
        throw std::runtime_error("a ring operation allocated a slot-sized buffer (" + std::to_string(largest_allocation) + " bytes, phase " +
                                 std::to_string(rb_ring_phase) + ", frame " + std::to_string(step::counters_get().completed) + ")");
    return result;
}
step::session::Result rb_ring_hook(std::uint8_t* rdram) {
    using step::session::Action;
    if (!rb_ring_active.load() || rb_ring_done.load()) return {};
    const auto completed = step::counters_get().completed;
    std::string why;
    const auto proceed = [&] {
        require(step::session::step(false), "the ring script could not grant a frame");
        return step::session::Result{Action::proceed, 0};
    };
    if (rb_ring_phase == 0) {
        require(completed == 0, "the ring script must start at frontier 0");
        require(!ckpt::ring::configured() && !ckpt::ring::valid(0), "a ring exists before configure");
        require(!ckpt::ring::configure(rdram, 1, 0, why) && !why.empty(), "a one-slot ring was accepted");
        require(!ckpt::ring::configure(rdram, 65, 0, why), "a 65-slot ring was accepted");
        require(!ckpt::ring::configure(rdram, 5, 1000, why) && why.find("above the cap") != std::string::npos,
                "the byte cap was not enforced");
        require(!ckpt::ring::configured(), "a refused configure left a ring behind");
        require(ckpt::ring::configure(rdram, 5, 0, why), "a five-slot ring was refused");
        require(!ckpt::ring::configure(rdram, 5, 0, why), "the ring was configured twice");
        require(!ckpt::ring::save(rdram, 3, why) && why.find("not the current frontier") != std::string::npos,
                "a save for a frame that is not the frontier was accepted");
        rb_ring_snaps[0] = ck_snap(rdram);
        require(rb_ring_op([&] { return ckpt::ring::save(rdram, 0, why); }, false), "the first ring save was refused");
        rb_ring_phase = 1;
        return proceed();
    }
    if (rb_ring_phase == 1) { // fill and wrap the ring: frames 1..9 in five slots
        rb_ring_snaps[completed] = ck_snap(rdram);
        require(rb_ring_op([&] { return ckpt::ring::save(rdram, completed, why); }, completed >= 5), "a ring save was refused");
        if (completed < 9) return proceed();
        for (std::uint64_t frame = 5; frame <= 9; ++frame) require(ckpt::ring::valid(frame), "a slot inside the window is not valid");
        for (std::uint64_t frame = 0; frame <= 4; ++frame) require(!ckpt::ring::valid(frame), "an overwritten slot is still valid");
        require(ckpt::ring::can_restore(rdram, 7, why), "the dry run refused a valid slot");
        require(completed == 9 && ck_snap(rdram) == rb_ring_snaps[9], "the dry run changed the state");
        // (restore is per rollback, not per tick, and parses the message state into temporaries: not allocation-checked)
        require(rb_ring_op([&] { return ckpt::ring::restore(rdram, 7, why); }, false), "restoring slot 7 was refused");
        require(step::counters_get().completed == 7, "restore did not rewind the frame counter");
        require(ck_snap(rdram) == rb_ring_snaps[7], "restore did not reproduce the saved frontier");
        // The timeline moved: every younger slot is stale and must never be restorable.
        require(!ckpt::ring::valid(8) && !ckpt::ring::valid(9), "restore left a younger slot valid (a stale future)");
        require(ckpt::ring::valid(5) && ckpt::ring::valid(6) && ckpt::ring::valid(7), "restore invalidated an older slot");
        require(!ckpt::ring::restore(rdram, 8, why) && why == "no ring slot for that frame", "an invalidated slot was restored");
        require(!ckpt::ring::can_restore(rdram, 3, why) && step::counters_get().completed == 7, "a refused restore changed the frontier");
        rb_ring_phase = 2;
        return proceed();
    }
    if (rb_ring_phase == 2) { // replay from the restored slot: the same frontiers, slot by slot
        require(completed == 8 && ck_snap(rdram) == rb_ring_snaps[8], "re-running from a restored slot differs from its first visit");
        require(rb_ring_op([&] { return ckpt::ring::save(rdram, 8, why); }), "re-saving frame 8 was refused");
        rb_ring_phase = 3;
        return proceed();
    }
    if (rb_ring_phase == 3) {
        require(completed == 9 && ck_snap(rdram) == rb_ring_snaps[9], "frontier 9 differs after the replay");
        require(rb_ring_op([&] { return ckpt::ring::save(rdram, 9, why); }), "re-saving frame 9 was refused");
        // A save refused by the read-only validation touches no slot: every slot inside the window stays restorable.
        ck_validate_refuse.store(true);
        require(!ckpt::ring::save(rdram, 9, why) && why == "fixture precondition", "a refused save was not reported");
        require(ckpt::ring::valid(5) && ckpt::ring::valid(6) && ckpt::ring::valid(7) && ckpt::ring::valid(8) && ckpt::ring::valid(9),
                "a refused save destroyed a slot that is still needed");
        require(!ckpt::ring::can_restore(rdram, 7, why) && why == "fixture restore precondition", "the dry run ignored a refusal");
        require(!ckpt::ring::restore(rdram, 7, why) && ckpt::ring::valid(8) && step::counters_get().completed == 9,
                "a refused restore changed the ring or the frontier");
        ck_validate_refuse.store(false);
        require(ckpt::ring::can_restore(rdram, 7, why), "the dry run stayed refused");
        const auto stats = ckpt::ring::stats();
        require(stats.slots == 5 && stats.slot_bytes == 0x20000 && stats.restores == 1 && stats.regrows == 0 && stats.invalidations >= 2,
                "the ring statistics are wrong");
        rb_ring_done.store(true);
        return {};
    }
    return {};
}
void checkpoint_ring_run(bool mutate) {
    if (mutate) ckpt::ring::set_test_mutation(1);
    step::session::set_hook(&rb_ring_hook);
    CkRun run;
    try {
        rb_ring_active.store(true);
        step::wake();
        until_for(10000ms, [] { return rb_ring_done.load() || guest_failed.load(); }, "the ring script did not finish");
        require(!guest_failed.load(), "the ring script failed");
        run.finish();
        require(!guest_failed.load() && !step::status().error[0], "the ring fixture failed");
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}
void checkpoint_ring_case() {
    const auto root = std::filesystem::temp_directory_path() /
        ("sk2-ring-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(root);
    const auto good = rb_exec("--checkpoint-ring-run", root / "good.log");
    require(good.code == 0 && good.output.find("tests passed") != std::string::npos, ("the ring script failed:\n" + good.output).c_str());
    // Mutation: restore leaves the younger slots valid. The script must notice.
    const auto bad = rb_exec("--checkpoint-ring-run mutate", root / "bad.log");
    require(bad.code != 0 && bad.output.find("younger slot") != std::string::npos,
            ("the ring script missed a restore that does not invalidate younger slots:\n" + bad.output).c_str());
    std::filesystem::remove_all(root);
}

// ---- S1/S2: the session child ----------------------------------------------------------------------------------------------
std::map<std::string, std::string> rb_kv;
std::string rb_arg(const char* key, const char* fallback = "") {
    const auto found = rb_kv.find(key);
    return found == rb_kv.end() ? fallback : found->second;
}
std::uint64_t rb_num(const char* key, std::uint64_t fallback) {
    const auto found = rb_kv.find(key);
    return found == rb_kv.end() ? fallback : std::stoull(found->second);
}
std::vector<CkSnap> rb_visits;   // the LAST visit of every frontier (the committed branch)
std::vector<char> rb_seen;
std::vector<std::uint64_t> rb_tick_times;
std::string rb_inject;
bool rb_fired = false;
std::uint64_t rb_last_load = 0;
std::uint64_t rb_first_load = UINT64_MAX; // the oldest frame any rollback restored
std::atomic<bool> rb_hold{false};
std::atomic<std::uint64_t> rb_clock{0};
std::uint64_t rb_now() { return rb_clock.load(); }
void rb_advance(std::uint64_t ns) { rb_clock.fetch_add(ns); }
std::uint64_t rb_cost(const sk2::rollback::Event& event) {
    return event.kind == sk2::rollback::Event::Kind::advance ? 4'000'000 : 2'000'000;
}
// The live source's fake device layer: sampling call n returns, for slot s, the pad of rb_frame("multi", n), so what the committed
// tape must hold at tick t is known without running anything (one call per tick, call index = tick).
//
// pump=thread: the devices are read by a producer thread, as the frontend's main loop reads them (sk2::rollback::pump_devices()),
// and the session's ticks only copy what it published. The fake device then returns the pad of rb_frame("multi", rb_device_frame),
// and each tick waits, before it samples, until the producer has read the devices after the fixture moved them to this tick: the
// tape is the same as with one call per tick. block=A:B closes a gate from tick A (after its read) to tick B: the producer is held
// INSIDE the device read, as by a lock of the device layer, while the ticks go on.
std::atomic<std::uint64_t> rb_sampler_calls{0}, rb_assign_requests{0}, rb_current_tick{0};
std::atomic<bool> rb_ready{true};
std::uint64_t rb_detach_port = 99, rb_detach_from = 0, rb_detach_to = 0;
bool rb_quit_fired = false;
bool rb_pump_mode = false;
thread_local bool rb_is_producer = false;
std::atomic<bool> rb_pump_stop{false}, rb_gate_closed{false}, rb_gate_inside{false}, rb_gate_timed_out{false};
std::atomic<std::uint64_t> rb_pump_passes{0}, rb_device_frame{0}, rb_calls_off_producer{0};
std::uint64_t rb_block_from = UINT64_MAX, rb_block_to = UINT64_MAX;
// In pump mode every call into the fake device layer must come from the producer: one from a tick is what the patch removes.
void rb_device_call() { if (rb_pump_mode && !rb_is_producer) rb_calls_off_producer.fetch_add(1); }
struct RbFakeSampler final : sk2::rollback::DeviceSampler {
    bool sample(unsigned count, sk2::rollback::PadInput* out) noexcept override {
        rb_device_call();
        if (rb_pump_mode && rb_gate_closed.load()) { // held inside the device read; the watchdog turns a deadlock into a failure
            rb_gate_inside.store(true);
            const auto give_up = std::chrono::steady_clock::now() + 30s;
            while (rb_gate_closed.load() && !rb_pump_stop.load()) {
                if (std::chrono::steady_clock::now() > give_up) { rb_gate_timed_out.store(true); break; }
                std::this_thread::sleep_for(100us);
            }
            rb_gate_inside.store(false);
        }
        const auto calls = rb_sampler_calls.fetch_add(1);
        const auto frame = rb_frame("multi", rb_pump_mode ? rb_device_frame.load() : calls);
        for (unsigned slot = 0; slot < count; ++slot) out[slot] = sk2::rollback::pad_of(frame, slot);
        return true;
    }
};
void rb_request_assignment(unsigned) { rb_device_call(); rb_assign_requests.fetch_add(1); }
bool rb_ready_hook(unsigned, std::string& why) {
    rb_device_call();
    if (rb_ready.load()) return true;
    why = "the fixture frontend is not ready";
    return false;
}
bool rb_attached(unsigned slot) {
    rb_device_call();
    const auto tick = rb_current_tick.load();
    return !(slot == rb_detach_port && tick >= rb_detach_from && tick < rb_detach_to);
}
std::string rb_describe(unsigned slot) { rb_device_call(); return "fixture device " + std::to_string(slot); }
bool rb_captured() { rb_device_call(); return false; }
sk2::rollback::DeviceHooks rb_device_hooks;
// The producer thread of pump mode; stopped and joined before the fixture leaves.
struct RbPump {
    std::thread thread;
    void start() {
        thread = std::thread([] {
            rb_is_producer = true;
            while (!rb_pump_stop.load()) {
                sk2::rollback::pump_devices();
                rb_pump_passes.fetch_add(1);
                std::this_thread::sleep_for(100us);
            }
        });
    }
    ~RbPump() {
        rb_pump_stop.store(true);
        rb_gate_closed.store(false);
        if (thread.joinable()) thread.join();
    }
};
// On a guest thread (the tick hook): never throws; a producer that does not come is reported and fails the case in the parent.
void rb_pump_wait(const std::function<bool()>& reached) {
    const auto give_up = std::chrono::steady_clock::now() + 30s;
    while (!reached()) {
        if (std::chrono::steady_clock::now() > give_up) { rb_gate_timed_out.store(true); return; }
        std::this_thread::sleep_for(50us);
    }
}
void rb_on_tick(std::uint64_t tick, std::uint64_t start_ns) {
    rb_current_tick.store(tick);
    rb_tick_times.push_back(start_ns);
    ck_validate_refuse.store(false); // an injected save refusal covers exactly one event: not the next tick's dry run either
    if (!rb_pump_mode) return;
    if (tick == rb_block_to) rb_gate_closed.store(false);
    if (rb_gate_closed.load()) return; // the producer is held inside the device read: this tick samples what was published last
    // The devices move to this tick, and the tick samples once the producer has read them: two whole passes after the move.
    rb_device_frame.store(tick);
    const auto target = rb_pump_passes.load() + 2;
    rb_pump_wait([&] { return rb_pump_passes.load() >= target; });
    if (tick == rb_block_from) { // from here on the producer is held inside the device read
        rb_gate_closed.store(true);
        rb_pump_wait([] { return rb_gate_inside.load(); });
    }
}
void rb_on_frontier(std::uint64_t completed) {
    if (completed >= rb_visits.size()) {
        rb_visits.resize(completed + 1);
        rb_seen.resize(completed + 1, 0);
    }
    rb_visits[completed] = ck_snap(memory);
    rb_seen[completed] = 1;
    if (rb_inject == "f4plan" && completed == 16) ck_refuse_restore.store(true); // the next correction (frame 15) is refused at planning
}
void rb_before_event(const sk2::rollback::Event& event) {
    using Kind = sk2::rollback::Event::Kind;
    ck_validate_refuse.store(false); // an injected refusal lasts for exactly one event
    if (event.kind == sk2::rollback::Event::Kind::load) rb_last_load = event.frame;
    if (event.kind == sk2::rollback::Event::Kind::load && event.frame < rb_first_load) rb_first_load = event.frame;
    if (rb_num("quit_at", 0) && event.kind == sk2::rollback::Event::Kind::advance && event.frame == rb_num("quit_at", 0) && !rb_quit_fired) {
        rb_quit_fired = true; // an unbounded (live) session ends when the fixture says so
        ultramodern::quit();
    }
    if (rb_inject == "f2" && event.kind == Kind::save && !event.rolling_back && event.frame == 12 && !rb_fired) {
        rb_fired = true;
        ck_validate_refuse.store(true);
    } else if ((rb_inject == "f6" || rb_inject == "f5halt") && event.kind == Kind::save && event.rolling_back &&
               event.frame == rb_last_load + 1 && event.frame >= 12 && !rb_fired) {
        rb_fired = true; // the re-save of the first frame after the load fails: a hole in the ring
        ck_validate_refuse.store(true);
    } else if (rb_inject == "f4load" && event.kind == Kind::load && event.frame >= 12 && !rb_fired) {
        rb_fired = true; // the dry run at planning passed; the restore itself is refused
        ck_refuse_restore.store(true);
    } else if (rb_inject == "f3" && event.kind == Kind::advance && event.frame == rb_num("door", 10) && !rb_fired) {
        rb_fired = true; // a guest thread appears, parked at a site the checkpoint cannot capture
        ck_spawn_late.store(true);
    } else if (rb_inject == "pause" && event.kind == Kind::advance && event.frame == 20 && !rb_fired) {
        rb_fired = true;
        sk2::rollback::request_pause();
    } else if (rb_inject == "quit" && event.kind == Kind::advance && event.frame == 20 && !rb_fired) {
        rb_fired = true;
        ultramodern::quit();
    } else if (rb_inject == "hold" && event.kind == Kind::save && !event.rolling_back && event.frame == 20 && !rb_fired) {
        rb_fired = true;
        rb_hold.store(true);
        while (rb_hold.load() && !exited.load()) std::this_thread::sleep_for(1ms);
    }
}
std::string rb_snap_line(std::size_t index, const CkSnap& snap) {
    std::ostringstream line;
    line << "SNAP " << index << ' ' << snap.completed << ' ' << snap.vis << ' ' << snap.hash;
    for (const auto value : snap.out) line << ' ' << value;
    for (const auto value : snap.domains) line << ' ' << value;
    return line.str();
}
void rb_write_result(const std::filesystem::path& file, const sk2::rollback::Status* status) {
    std::ofstream out(file, std::ios::trunc);
    for (std::size_t f = 0; f < rb_visits.size(); ++f) if (rb_seen[f]) out << rb_snap_line(f, rb_visits[f]) << '\n';
    if (status) {
        const auto stat = [&](const char* name, std::uint64_t value) { out << "STAT " << name << ' ' << value << '\n'; };
        stat("tick", status->tick); stat("head", status->head); stat("rollbacks", status->rollbacks);
        stat("resim_frames", status->resim_frames); stat("hidden_frames", status->hidden_frames);
        stat("visible_frames", status->visible_frames); stat("checkpoints", status->checkpoints);
        stat("checkpoint_refusals", status->checkpoint_refusals); stat("restores", status->restores);
        stat("restore_refusals", status->restore_refusals); stat("deep_rollbacks", status->deep_rollbacks);
        stat("stalled_ticks", status->stalled_ticks); stat("catchup_steps", status->catchup_steps);
        stat("deadline_misses", status->deadline_misses); stat("deadline_resets", status->deadline_resets);
        stat("ring_regrows", status->ring_regrows); stat("ring_invalidations", status->ring_invalidations);
        stat("ring_gaps", status->ring_gaps); stat("unsafe_steps", status->unsafe_steps);
        for (unsigned pad = 0; pad < 4; ++pad) stat(("pad_mispredictions_" + std::to_string(pad)).c_str(), status->pad_mispredictions[pad]);
        stat("committed_records", status->committed_records); stat("committed_through", status->committed_through);
        stat("sampler_calls", rb_sampler_calls.load()); stat("assign_requests", rb_assign_requests.load()); stat("log_ticks", status->log_ticks);
        {
            const auto& d = status->devices;
            stat("dev_published", d.published ? 1 : 0); stat("dev_publications", d.publications); stat("dev_read_max_us", d.read_max_us);
            stat("dev_slow_reads", d.slow_reads); stat("dev_gap_max_us", d.gap_max_us); stat("dev_age_max_us", d.age_max_us);
            stat("dev_repeated_ticks", d.repeated_ticks); stat("dev_stale_ticks", d.stale_ticks);
            stat("dev_unpublished_ticks", d.unpublished_ticks); stat("dev_busy_reads", d.busy_reads);
            stat("dev_sample_max_us", d.sample_max_us); stat("dev_slow_samples", d.slow_samples);
            stat("dev_calls_off_producer", rb_calls_off_producer.load()); stat("dev_gate_timed_out", rb_gate_timed_out.load() ? 1 : 0);
            stat("dev_described", status->ports[0].device == "fixture device 0" ? 1 : 0);
        }
        stat("prologue_frames", status->prologue_frames); stat("prologue_done", status->prologue_done ? 1 : 0);
        stat("prologue_hashed", status->prologue_hashed ? 1 : 0); stat("prologue_hash", status->prologue_hash);
        stat("first_load_frame", rb_first_load); // the oldest frame a rollback went back to (UINT64_MAX: none)
        for (unsigned port = 0; port < 4; ++port) {
            stat(("port_detached_ticks_" + std::to_string(port)).c_str(), status->ports[port].detached_ticks);
            stat(("port_attached_" + std::to_string(port)).c_str(), status->ports[port].attached ? 1 : 0);
        }
        stat("cost_save_n", status->cost_save.n); stat("cost_dry_run_n", status->cost_dry_run.n); stat("cost_restore_n", status->cost_restore.n);
        stat("cost_hidden_n", status->cost_hidden.n); stat("cost_visible_n", status->cost_visible.n);
        stat("uncorrectable", status->uncorrectable ? 1 : 0); stat("committed_ok", status->committed_ok ? 1 : 0);
        for (std::size_t depth = 0; depth < status->depth_hist.size(); ++depth)
            stat(("depth_" + std::to_string(depth)).c_str(), status->depth_hist[depth]);
        out << "TEXT state " << status->state << '\n' << "TEXT error " << status->error << '\n'
            << "TEXT last_refusal " << status->last_refusal << '\n';
    }
    out << "CLOCK " << rb_clock.load() << '\n' << "TICKS";
    for (const auto time : rb_tick_times) out << ' ' << time;
    out << '\n';
}
// The reference child and the session child share the guest and the frame generator: only the driver differs.
void rollback_child() {
    const std::filesystem::path result = rb_arg("out"), tape = rb_arg("tape");
    const std::string scenario = rb_arg("scenario", "session");
    rb_inject = rb_arg("inject");
    ck_input_mode = true;
    if (scenario == "ref") {
        require(sk2::input::start_replay(tape, rb_identity(), false, 0), "cannot replay the reference tape");
        CkRun run;
        try {
            rb_on_frontier(0);
            for (std::uint64_t f = 0; f < rb_num("frames", rb_frames); ++f) {
                if (rb_num("spawn", 0) && f == rb_num("spawn", 0)) ck_spawn_late.store(true);
                ck_step(1);
                rb_on_frontier(f + 1);
            }
            run.finish();
            require(!guest_failed.load() && !step::status().error[0], "the reference run failed");
        } catch (...) { run.abort(); throw; }
        sk2::input::stop();
        run.cleanup();
        rb_write_result(result, nullptr);
        return;
    }
    std::vector<sk2::input::Frame> frames;
    std::string error;
    require(sk2::input::load_tape(tape, rb_identity(), false, 0, frames, error), error.c_str());
    sk2::rollback::Settings settings;
    {
        std::string delay_error;
        require(sk2::rollback::parse_delays(rb_arg("d", "2"), settings.delay, delay_error), delay_error.c_str());
    }
    settings.window = static_cast<unsigned>(rb_num("w", 8));
    settings.period_us = static_cast<std::int64_t>(rb_num("period", 0));
    settings.predict_from = rb_num("p", 0);
    settings.max_catchup = static_cast<unsigned>(rb_num("catchup", 2));
    settings.start_paused = rb_num("paused", 0) != 0;
    settings.ring_cap_mb = rb_num("cap_mb", 0);
    settings.tape_out = rb_arg("tape_out");
    settings.prologue = rb_arg("prologue");
    sk2::rollback::TestHooks hooks;
    hooks.on_frontier = rb_on_frontier;
    hooks.before_event = rb_before_event;
    hooks.on_tick = rb_on_tick;
    hooks.mutation = static_cast<unsigned>(rb_num("mutation", 0));
    if (rb_num("clock", 0)) { // a fake clock: the session never sleeps, work costs what the fixture says it costs
        hooks.now_ns = rb_now;
        hooks.advance_ns = rb_advance;
        if (rb_num("cost", 0)) hooks.event_cost_ns = rb_cost;
    }
    std::unique_ptr<sk2::rollback::InputSource> source;
    if (rb_arg("source", "tape") == "live") {
        const bool modal = rb_arg("assign", "mirror") == "modal";
        settings.live = true;
        settings.players = static_cast<unsigned>(rb_num("players", 2));
        settings.assign_modal = modal;
        if (!rb_arg("log").empty()) settings.log_path = rb_arg("log");
        rb_ready.store(!modal);
        if (!rb_arg("detach").empty()) { // "port:from:to"
            const auto text = rb_arg("detach");
            const auto first = text.find(':'), second = text.find(':', first + 1);
            rb_detach_port = std::stoull(text.substr(0, first));
            rb_detach_from = std::stoull(text.substr(first + 1, second - first - 1));
            rb_detach_to = std::stoull(text.substr(second + 1));
        }
        rb_pump_mode = rb_arg("pump") == "thread";
        if (!rb_arg("block").empty()) { // "from:to"
            const auto text = rb_arg("block");
            const auto colon = text.find(':');
            rb_block_from = std::stoull(text.substr(0, colon));
            rb_block_to = std::stoull(text.substr(colon + 1));
        }
        rb_device_hooks = {rb_request_assignment, rb_ready_hook, rb_attached, rb_pump_mode ? rb_describe : nullptr, rb_pump_mode ? rb_captured : nullptr};
        sk2::rollback::set_device_hooks(&rb_device_hooks);
        const unsigned mutation = static_cast<unsigned>(rb_num("mutation", 0));
        source = std::make_unique<sk2::rollback::LiveSource>(settings.players, std::make_unique<RbFakeSampler>(), &rb_device_hooks,
                                                             mutation >= 6 ? mutation : 0, rb_pump_mode);
    } else {
        source = std::make_unique<sk2::rollback::ScriptedSource>(frames);
    }
    sk2::rollback::install(settings, std::move(source), &hooks);
    RbPump pump; // the devices' own thread (pump=thread); it outlives the run and is joined before the fixture leaves
    if (rb_pump_mode) pump.start();
    if (rb_num("ring_mutation", 0)) ckpt::ring::set_test_mutation(1);
    const bool control = scenario == "control";
    CkRun run(5000, false, control);
    std::string status_text;
    try {
        require(sk2::rollback::begin_installed(rb_identity(), 0, error), error.c_str());
        step::wake();
        const auto state = [] { return sk2::rollback::status().state; };
        if (scenario == "session") {
            if (rb_arg("source", "tape") == "live" && rb_arg("assign", "mirror") == "modal") { // F8
                until_for(20000ms, [&] { return state() == "assigning" || guest_failed.load(); }, "the live session did not enter assigning");
                std::this_thread::sleep_for(250ms);
                const auto waiting = sk2::rollback::status();
                require(waiting.tick == 0 && waiting.head == 0 && step::counters_get().completed == 0 && (rb_pump_mode || rb_sampler_calls.load() == 0) &&
                        rb_assign_requests.load() == 1 && waiting.assign_wait == "the fixture frontend is not ready" && step::status().paused,
                        "an assigning session ran, sampled, did not ask exactly once, or did not publish its frontier");
                rb_ready.store(true);
            }
            if (rb_inject == "pause") {
                until_for(20000ms, [&] { return state() == "paused" || guest_failed.load(); }, "the session did not pause");
                require(step::status().paused, "a paused session did not publish the frontier as paused");
                const auto paused = sk2::rollback::status();
                std::this_thread::sleep_for(150ms);
                const auto later = sk2::rollback::status();
                require(later.tick == paused.tick && later.head == paused.head && later.hidden_frames == paused.hidden_frames &&
                        later.visible_frames == paused.visible_frames, "a paused session kept running");
                require(paused.tick == 21 && paused.head == 21, "the pause was not honoured at the tick boundary");
                sk2::rollback::request_resume();
            } else if (rb_num("paused", 0)) {
                until_for(20000ms, [&] { return state() == "paused" || guest_failed.load(); }, "the session did not start paused");
                std::this_thread::sleep_for(100ms);
                require(sk2::rollback::status().tick == 0 && step::counters_get().completed == 0, "a session that starts paused ran");
                sk2::rollback::request_resume();
            }
            until_for(60000ms, [&] {
                const auto current = state();
                return current == "done" || current == "halted" || exited.load() || guest_failed.load();
            }, "the session did not end");
        }
        require(!guest_failed.load(), "a fixture guest failed");
        run.finish();
    } catch (...) { run.abort(); throw; }
    sk2::input::stop();
    // A session that halted at boot ran no tick and has nothing to commit: the recorder rightly reports an empty tape.
    require(sk2::input::result().ok || sk2::rollback::status().committed_records == 0,
            ("the committed tape did not finalize: " + sk2::input::result().error).c_str());
    run.cleanup();
    const auto status = sk2::rollback::status();
    rb_write_result(result, &status);
}

// ---- the parent side -----------------------------------------------------------------------------------------------------------
struct RbResult {
    std::map<std::size_t, CkSnap> snaps;
    std::map<std::string, std::uint64_t> stat;
    std::map<std::string, std::string> text;
    std::vector<std::uint64_t> ticks;
    std::vector<std::uint64_t> real; // the net fixture: when each tick started on the machine's real clock (shared by the children)
    std::uint64_t clock = 0;
    std::uint64_t at(const std::string& name) const {
        const auto found = stat.find(name);
        if (found == stat.end()) throw std::runtime_error("the child reported no " + name);
        return found->second;
    }
};
RbResult rb_parse(const std::filesystem::path& file) {
    RbResult result;
    std::ifstream in(file);
    require(static_cast<bool>(in), "a rollback child wrote no result file");
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        std::string kind;
        fields >> kind;
        if (kind == "SNAP") {
            std::size_t index = 0;
            CkSnap snap;
            fields >> index >> snap.completed >> snap.vis >> snap.hash;
            for (auto& value : snap.out) fields >> value;
            for (auto& value : snap.domains) fields >> value;
            require(static_cast<bool>(fields), "malformed SNAP line");
            result.snaps[index] = snap;
        } else if (kind == "STAT") {
            std::string name;
            std::uint64_t value = 0;
            fields >> name >> value;
            result.stat[name] = value;
        } else if (kind == "TEXT") {
            std::string name;
            fields >> name;
            std::string rest;
            std::getline(fields, rest);
            result.text[name] = rest.empty() ? rest : rest.substr(1);
        } else if (kind == "CLOCK") {
            fields >> result.clock;
        } else if (kind == "TICKS") {
            std::uint64_t time = 0;
            while (fields >> time) result.ticks.push_back(time);
        } else if (kind == "REAL") {
            std::uint64_t time = 0;
            while (fields >> time) result.real.push_back(time);
        }
    }
    return result;
}
struct RbSetup {
    std::filesystem::path root;
    std::map<std::string, std::filesystem::path> tapes;
    std::map<std::string, RbResult> references;
    int serial = 0;
    RbSetup() {
        root = std::filesystem::temp_directory_path() /
            ("sk2-rollback-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directory(root);
    }
    ~RbSetup() { std::error_code ignored; std::filesystem::remove_all(root, ignored); }
    const std::filesystem::path& tape(const std::string& pattern) {
        auto& path = tapes[pattern];
        if (path.empty()) {
            path = root / (pattern + ".tape");
            rb_author_tape(path, pattern);
        }
        return path;
    }
    // Runs a child; returns its parsed result (and the committed tape path in `tape_out`).
    RbResult run(const std::string& pattern, const std::string& options, std::filesystem::path* tape_out = nullptr,
                 int* code = nullptr, std::string* output = nullptr) {
        const auto id = std::to_string(++serial);
        const auto out = root / ("result-" + id + ".txt");
        const auto committed = root / ("committed-" + id + ".tape");
        if (tape_out) *tape_out = committed;
        const auto executed = rb_exec("--rollback-child out=" + out.string() + " tape=" + tape(pattern).string() +
                                      " tape_out=" + committed.string() + " " + options, root / ("log-" + id + ".txt"));
        if (code) *code = executed.code;
        if (output) *output = executed.output;
        if (!code && executed.code != 0)
            throw std::runtime_error("rollback child [" + options + "] failed:\n" + executed.output);
        if (executed.code != 0) return {};
        return rb_parse(out);
    }
    const RbResult& reference(const std::string& pattern, const std::string& options = "") {
        const auto key = pattern + "|" + options;
        auto found = references.find(key);
        if (found == references.end()) found = references.emplace(key, run(pattern, "scenario=ref " + options)).first;
        return found->second;
    }
};
// First frontier at which the session's last visit differs from the reference, or -1.
long long rb_first_difference(const RbResult& reference, const RbResult& session, std::uint64_t last_frontier = rb_frames) {
    for (std::uint64_t f = 0; f <= last_frontier; ++f) {
        const auto a = reference.snaps.find(f), b = session.snaps.find(f);
        if (a == reference.snaps.end() || b == session.snaps.end()) return static_cast<long long>(f);
        if (!(a->second == b->second)) return static_cast<long long>(f);
    }
    return -1;
}
// The per-pad delays of a child option string: "d=0,3,1,8" or "d=3" (shorthand for all pads).
sk2::rollback::Delays rb_delays(const std::string& text) {
    sk2::rollback::Delays delays{};
    std::string error;
    require(sk2::rollback::parse_delays(text, delays, error), error.c_str());
    return delays;
}
std::string rb_text(const sk2::rollback::Delays& delays) {
    std::string text;
    for (const auto value : delays) text += (text.empty() ? "" : ",") + std::to_string(value);
    return text;
}
unsigned rb_max(const sk2::rollback::Delays& delays) { return *std::max_element(delays.begin(), delays.end()); }
struct RbModel {
    std::uint64_t rollbacks = 0, resim = 0;
    std::vector<std::uint64_t> depth;
    std::array<std::uint64_t, 4> pad_mispredictions{};
};
// The session's rule re-derived from the design, per pad: every frame is simulated at its own tick (prediction from tick 0);
// a pad with delay 0 is local and never predicted; a remote pad's frame f arrives at tick f + D and a served value that
// differs from it is that pad's misprediction; the rollback goes to the oldest contradicted frame; every re-served frame uses
// what is confirmed by then, and repeat-last-confirmed of that pad for the rest.
RbModel rb_model(const std::vector<sk2::input::Frame>& truth, const sk2::rollback::Delays& delay) {
    RbModel model;
    model.depth.assign(rb_max(delay) + 1, 0);
    const std::uint64_t n = truth.size();
    using Pad = sk2::rollback::PadInput;
    std::vector<std::array<Pad, 4>> served(n);
    std::array<std::uint64_t, 4> confirmed{};
    std::uint64_t head = 0;
    const auto predict = [&](unsigned pad) { return confirmed[pad] == 0 ? Pad{} : sk2::rollback::pad_of(truth[confirmed[pad] - 1], pad); };
    const auto serve = [&](std::uint64_t f, unsigned pad) { return f < confirmed[pad] ? sk2::rollback::pad_of(truth[f], pad) : predict(pad); };
    const auto all_confirmed = [&] { for (const auto count : confirmed) if (count != n) return false; return true; };
    for (std::uint64_t tick = 0; !all_confirmed(); ++tick) {
        std::uint64_t mismatch = UINT64_MAX;
        for (unsigned pad = 0; pad < 4; ++pad) {
            if (tick < delay[pad] || tick - delay[pad] >= n) continue;
            const std::uint64_t arriving = tick - delay[pad];
            if (delay[pad] > 0 && arriving < head && !(served[arriving][pad] == sk2::rollback::pad_of(truth[arriving], pad))) {
                ++model.pad_mispredictions[pad];
                mismatch = std::min(mismatch, arriving);
            }
            ++confirmed[pad];
        }
        if (mismatch != UINT64_MAX) {
            const auto depth = head - mismatch;
            ++model.rollbacks;
            model.resim += depth;
            ++model.depth.at(depth);
            for (std::uint64_t f = mismatch; f < head; ++f) for (unsigned pad = 0; pad < 4; ++pad) served[f][pad] = serve(f, pad);
        }
        if (tick < n) {
            for (unsigned pad = 0; pad < 4; ++pad) served[tick][pad] = serve(tick, pad);
            head = tick + 1;
        }
    }
    return model;
}
std::vector<sk2::input::Frame> rb_load(const std::filesystem::path& path) {
    std::vector<sk2::input::Frame> frames;
    std::string error;
    require(sk2::input::load_tape(path, rb_identity(), false, 0, frames, error), error.c_str());
    return frames;
}
// The committed tape holds exactly the first `count` records of the source, byte for byte, and is finalised.
void rb_check_committed(const std::filesystem::path& source, const std::filesystem::path& committed, std::uint64_t count) {
    const auto raw = [](const std::filesystem::path& path) {
        std::ifstream in(path, std::ios::binary);
        return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    constexpr std::size_t record = 23, footer = 24;
    const auto a = raw(source), b = raw(committed);
    const auto first = rb_load(source), second = rb_load(committed); // load_tape validates the footer, hash and identity
    require(second.size() == count, "the committed tape holds a different number of records than the session committed");
    require(first.size() >= count, "the source is shorter than the committed tape");
    for (std::uint64_t i = 0; i < count; ++i) require(rb_same(first[i], second[i]), "a committed record differs from the source record");
    require(a.size() >= footer + first.size() * record && b.size() >= footer + count * record, "tape sizes are inconsistent");
    const auto a_records = a.size() - footer - first.size() * record, b_records = b.size() - footer - count * record;
    require(std::equal(a.begin() + static_cast<std::ptrdiff_t>(a_records), a.begin() + static_cast<std::ptrdiff_t>(a_records + count * record),
                       b.begin() + static_cast<std::ptrdiff_t>(b_records)),
            "the committed records are not byte-equal to the source records");
}

// The counters the model predicts for a P=0 session (every frame simulated at its own tick), compared pad by pad.
bool rb_matches_model(const RbResult& session, const RbModel& model, std::string& why) {
    const auto differ = [&](const std::string& text) { why = text; return false; };
    if (session.at("rollbacks") != model.rollbacks) return differ("rollbacks " + std::to_string(session.at("rollbacks")) + " != model " + std::to_string(model.rollbacks));
    if (session.at("resim_frames") != model.resim) return differ("resim frames differ");
    // The per-operation cost counters count what happened: every ring save, restore, hidden and visible frame (a frame is timed when the
    // idle guest is next reached, so the last frame is counted too); the read-only restore check runs only where a pad is predicted.
    if (session.at("cost_save_n") != session.at("checkpoints") + session.at("checkpoint_refusals")) return differ("save cost count differs");
    if (session.at("cost_restore_n") != session.at("restores") + session.at("restore_refusals")) return differ("restore cost count differs");
    if (session.at("cost_hidden_n") != session.at("hidden_frames")) return differ("hidden frame cost count differs");
    if (session.at("cost_visible_n") != session.at("visible_frames")) return differ("visible frame cost count differs");
    if ((session.at("cost_dry_run_n") != 0) != (model.rollbacks != 0)) return differ("the restore check ran (or did not) against the model");
    for (unsigned pad = 0; pad < 4; ++pad)
        if (session.at("pad_mispredictions_" + std::to_string(pad)) != model.pad_mispredictions[pad])
            return differ("mispredictions of pad " + std::to_string(pad) + " differ");
    for (std::size_t depth = 0; depth < model.depth.size(); ++depth)
        if (session.at("depth_" + std::to_string(depth)) != model.depth[depth]) return differ("depth histogram differs at depth " + std::to_string(depth));
    return true;
}

void rollback_session_case(const std::string& script) {
    require(!script.empty(), "--rollback-session needs the path of scripts/make-input-tape.py");
    rb_script = script;
    RbSetup setup;
    const auto source = setup.tape("multi");
    const auto truth = rb_load(source);
    require(truth.size() == rb_frames, "the authored tape has the wrong length");
    for (const auto& frame : truth)
        for (unsigned a = 0; a < 4; ++a) for (unsigned b = a + 1; b < 4; ++b)
            require(frame.pads[a].buttons != frame.pads[b].buttons, "the fixture tape mirrors one pad on another: it would hide per-pad bugs");
    const auto& reference = setup.reference("multi");
    require(reference.snaps.size() == rb_frames + 1, "the reference run did not visit every frontier");

    // Equality with the straight (no-delay) run for mixed per-pad delays; the counters follow the model derived from the design.
    for (const char* spec : {"0,3,1,8", "0,0,0,0", "2,2,2,2", "0,5,5,5", "3"}) {
        const auto delay = rb_delays(spec);
        const auto most = rb_max(delay);
        std::filesystem::path committed;
        const auto session = setup.run("multi", std::string("d=") + spec + " w=8 p=0", &committed);
        const auto where = rb_first_difference(reference, session);
        require(where < 0, (std::string("the committed branch differs from the straight run at frontier ") + std::to_string(where) +
                            " with D=" + spec).c_str());
        const auto model = rb_model(truth, delay);
        std::string why;
        require(rb_matches_model(session, model, why), (std::string("D=") + spec + ": the counters differ from the model: " + why).c_str());
        require(session.text.at("state") == "done", "the session did not complete");
        require(session.at("tick") == rb_frames + most, "the session skipped or repeated a tick");
        for (unsigned pad = 0; pad < 4; ++pad)
            if (delay[pad] == 0) require(session.at("pad_mispredictions_" + std::to_string(pad)) == 0, "a local pad was mispredicted");
        if (most > 0) {
            require(model.rollbacks > 0, "the tape never mispredicts: the fixture proves nothing");
            require(session.at("checkpoints") == rb_frames + model.resim - model.rollbacks, "unexpected number of ring saves");
            require(session.at("restores") == model.rollbacks && session.at("deep_rollbacks") == 0, "unexpected restores");
            require(session.at("hidden_frames") == model.resim && session.at("visible_frames") == rb_frames, "hidden/visible accounting");
            require(session.at("ring_regrows") == 0 && session.at("ring_gaps") == 0 && session.at("stalled_ticks") == 0,
                    "an undisturbed session reported a stall, gap or regrow");
        } else {
            require(session.at("rollbacks") == 0 && session.at("checkpoints") == 0 && session.at("restores") == 0,
                    "all-local pads used the ring");
        }
        if (std::string(spec) == "0,3,1,8") { // mixed delays: rollbacks of several depths, and only the remote pads mispredict
            unsigned buckets = 0;
            for (const auto count : model.depth) buckets += count != 0;
            require(buckets >= 3, "the mixed-delay fixture did not produce rollbacks of several depths");
            for (const unsigned pad : {1u, 2u, 3u})
                require(session.at("pad_mispredictions_" + std::to_string(pad)) > 0, "a remote pad was never mispredicted");
        }
        require(session.at("committed_ok") == 1 && session.at("unsafe_steps") == 0 && session.at("uncorrectable") == 0,
                "an undisturbed session reported an unsafe step");
        require(session.at("committed_records") == rb_frames, "the session did not commit every record");
        rb_check_committed(source, committed, rb_frames); // pad by pad, byte for byte
    }

    // Delay-only until frame 12, then prediction: the stall/catch-up path; same committed branch, rollbacks at most max D deep.
    {
        std::filesystem::path committed;
        const auto session = setup.run("multi", "d=0,3,1,8 w=8 p=12 catchup=2", &committed);
        require(rb_first_difference(reference, session) < 0, "delay-only + catch-up changed the committed branch");
        require(session.at("catchup_steps") > 0 && session.text.at("state") == "done", "the catch-up path never ran");
        require(session.at("committed_ok") == 1, "the catch-up session reported an unsafe step");
        rb_check_committed(source, committed, rb_frames);
    }

    // Mutations: each must be caught. The log line says how.
    {
        const auto model = rb_model(truth, rb_delays("0,3,1,8"));
        const auto never = setup.run("multi", "d=0,3,1,8 w=8 p=0 mutation=1");
        require(rb_first_difference(reference, never) >= 0, "MUTATION (no Load on a mismatch) went unnoticed");
        std::cout << "mutation 'no Load on a mismatch': caught, first differing frontier " << rb_first_difference(reference, never) << '\n';
        const auto stale = setup.run("multi", "d=0,3,1,8 w=8 p=0 mutation=2");
        require(rb_first_difference(reference, stale) >= 0, "MUTATION (predicted inputs served in the resimulation) went unnoticed");
        std::cout << "mutation 'predicted inputs served in the resimulation': caught, first differing frontier "
                  << rb_first_difference(reference, stale) << '\n';
        std::filesystem::path swapped_tape;
        const auto swapped = setup.run("multi", "d=0,3,1,8 w=8 p=0 mutation=4", &swapped_tape);
        require(rb_first_difference(reference, swapped) >= 0, "MUTATION (pads 1 and 2 confirmations swapped) changed no state");
        bool tape_differs = false;
        try { rb_check_committed(source, swapped_tape, rb_frames); } catch (const std::runtime_error&) { tape_differs = true; }
        require(tape_differs, "MUTATION (pads 1 and 2 confirmations swapped) left the committed tape equal to the source");
        std::cout << "mutation 'pads 1 and 2 confirmations swapped': caught, first differing frontier "
                  << rb_first_difference(reference, swapped) << " and the committed tape differs from the source\n";
        // Predicting a pad from another pad's history only changes the speculation: the corrections still reach the same
        // committed branch, so it is the per-pad counters of the model that catch it.
        const auto other = setup.run("multi", "d=0,3,1,8 w=8 p=0 mutation=5");
        std::string why;
        require(!rb_matches_model(other, model, why), "MUTATION (a pad predicted from another pad's history) went unnoticed");
        require(rb_first_difference(reference, other) < 0, "predicting from another pad should still converge on the committed branch");
        std::cout << "mutation 'a pad predicted from another pad's history': caught by the per-pad model counters (rollbacks "
                  << other.at("rollbacks") << " vs model " << model.rollbacks << "), committed branch still converges\n";
    }

    // Pause, resume and quit during a session; a session that starts paused.
    {
        std::filesystem::path committed;
        const auto paused = setup.run("multi", "d=0,3,1,8 w=8 p=0 inject=pause", &committed);
        require(rb_first_difference(reference, paused) < 0 && paused.text.at("state") == "done", "pause/continue changed the result");
        rb_check_committed(source, committed, rb_frames);
        const auto started_paused = setup.run("multi", "d=0,3,1,8 w=8 p=0 paused=1", &committed);
        require(rb_first_difference(reference, started_paused) < 0, "a session that started paused changed the result");
        rb_check_committed(source, committed, rb_frames);
        // Quit mid-session: the guests stop, the unconfirmed truths are committed, and the tape is finalised.
        const auto quit = setup.run("multi", "d=0,3,1,8 w=8 p=0 inject=quit", &committed);
        require(quit.text.at("state") == "stopped", "a quit session did not end stopped");
        const auto records = quit.at("committed_records");
        require(records >= 20 && records < rb_frames, "a quit session committed an unexpected number of records");
        rb_check_committed(source, committed, records);
    }

    // Default off: no session installed, stepping through the control path behaves as before and reports no session.
    {
        const auto executed = rb_exec("--rollback-inert", setup.root / "inert.log");
        require(executed.code == 0 && executed.output.find("tests passed") != std::string::npos,
                ("the default-off child failed:\n" + executed.output).c_str());
    }
}

// F1 (environment and settings refusals) in a child that has stepping and checkpointing enabled but no session.
void rollback_env_child(bool live_variant, bool net_variant = false) {
    const auto root = std::filesystem::temp_directory_path() /
        ("sk2-rollback-env-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(root);
    const auto tape = root / "source.tape";
    rb_write_tape(tape, "multi");
    const auto expect = [&](const char* text, const std::function<void()>& body) {
        try { body(); }
        catch (const std::runtime_error& error) {
            if (std::string(error.what()).find(text) != std::string::npos &&
                std::string(error.what()).rfind("rollback session refused: ", 0) == 0) return;
            throw std::runtime_error(std::string("refused with the wrong text: ") + error.what() + " (expected \"" + text + "\")");
        }
        throw std::runtime_error(std::string("expected a refusal containing \"") + text + "\"");
    };
    const char* names[] = {"SK2_ROLLBACK_SESSION", "SK2_ROLLBACK_DELAY", "SK2_ROLLBACK_WINDOW", "SK2_ROLLBACK_PERIOD_US",
        "SK2_ROLLBACK_SOURCE", "SK2_ROLLBACK_POLICY", "SK2_ROLLBACK_PREDICT_FROM", "SK2_ROLLBACK_MAX_CATCHUP",
        "SK2_ROLLBACK_TAPE_OUT", "SK2_ROLLBACK_START_PAUSED", "SK2_ROLLBACK_RING_MB", "SK2_ROLLBACK_LOG",
        "SK2_ROLLBACK_COMMIT_HASH_EVERY", "SK2_ROLLBACK_PLAYERS", "SK2_ROLLBACK_ASSIGN", "SK2_ROLLBACK_FEED", "SK2_ROLLBACK_STICK",
        "SK2_ROLLBACK_NET_BIND", "SK2_ROLLBACK_NET_PEERS", "SK2_ROLLBACK_NET_SELF", "SK2_ROLLBACK_NET_PORTS", "SK2_ROLLBACK_INPUT_DELAY",
        "SK2_ROLLBACK_NET_TIMEOUT_MS", "SK2_ROLLBACK_NET_IMPAIR", "SK2_INPUT_REPLAY", "SK2_INPUT_RECORD"};
    int serial = 0;
    const auto attempt = [&](const char* text, std::initializer_list<std::pair<const char*, std::string>> settings) {
        for (const char* name : names) unsetenv(name);
        for (const auto& [name, value] : settings) environment(name, value);
        expect(text, [] { sk2::rollback::start(); });
        (void)serial;
    };
    const auto valid = [&](std::initializer_list<std::pair<const char*, std::string>> extra) {
        std::vector<std::pair<const char*, std::string>> all{{"SK2_ROLLBACK_SESSION", "1"}, {"SK2_ROLLBACK_SOURCE", "tape:" + tape.string()},
                                                              {"SK2_ROLLBACK_TAPE_OUT", (root / ("out-" + std::to_string(++serial))).string()}};
        for (const auto& item : extra) all.push_back(item);
        return all;
    };
    const auto with = [&](const char* text, std::initializer_list<std::pair<const char*, std::string>> extra) {
        for (const char* name : names) unsetenv(name);
        for (const auto& [name, value] : valid(extra)) environment(name, value);
        expect(text, [] { sk2::rollback::start(); });
    };
    // Without the opt-in flag: nothing happens, and a stray setting is a mistake, not a silent no-op.
    for (const char* name : names) unsetenv(name);
    sk2::rollback::start();
    require(!sk2::rollback::active(), "start() installed a session without SK2_ROLLBACK_SESSION");
    attempt("needs SK2_ROLLBACK_SESSION=1", {{"SK2_ROLLBACK_DELAY", "2"}});
    attempt("must be 1", {{"SK2_ROLLBACK_SESSION", "2"}});
    attempt("requires SK2_FRAME_STEP=1", {{"SK2_ROLLBACK_SESSION", "1"}});
    step::enable();
    attempt("requires SK2_CHECKPOINT=1", {{"SK2_ROLLBACK_SESSION", "1"}});
    ckpt::Config config;
    config.extents = ck_extents;
    config.address_limit = 0x20000;
    config.site_allowed = ck_site_allowed;
    ckpt::enable(config);
    with("excludes SK2_INPUT_RECORD and SK2_INPUT_REPLAY", {{"SK2_INPUT_REPLAY", tape.string()}});
    with("excludes SK2_INPUT_RECORD and SK2_INPUT_REPLAY", {{"SK2_INPUT_RECORD", (root / "rec").string()}});
    with("SK2_ROLLBACK_DELAY: a delay must be 0..8", {{"SK2_ROLLBACK_DELAY", "9"}});
    with("SK2_ROLLBACK_DELAY: a delay must be 0..8", {{"SK2_ROLLBACK_DELAY", "0,1,2,9"}});
    with("SK2_ROLLBACK_DELAY: a delay must be a single digit", {{"SK2_ROLLBACK_DELAY", "two"}});
    with("SK2_ROLLBACK_DELAY: a delay must be a single digit", {{"SK2_ROLLBACK_DELAY", "-1"}});
    with("SK2_ROLLBACK_DELAY: a delay must be a single digit", {{"SK2_ROLLBACK_DELAY", "1,,2,3"}});
    with("SK2_ROLLBACK_DELAY: give one delay for all pads or exactly four", {{"SK2_ROLLBACK_DELAY", "1,2,3"}});
    with("window must be 5..12", {{"SK2_ROLLBACK_DELAY", "0,5,1,2"}, {"SK2_ROLLBACK_WINDOW", "4"}}); // W < max D
    with("SK2_ROLLBACK_WINDOW must be 0..12", {{"SK2_ROLLBACK_WINDOW", "13"}});
    with("window must be 4..12", {{"SK2_ROLLBACK_DELAY", "4"}, {"SK2_ROLLBACK_WINDOW", "3"}}); // W < D
    with("SK2_ROLLBACK_PERIOD_US must be 0..1000000", {{"SK2_ROLLBACK_PERIOD_US", "-5"}});
    with("SK2_ROLLBACK_PERIOD_US must be 0..1000000", {{"SK2_ROLLBACK_PERIOD_US", "2000000"}});
    with("SK2_ROLLBACK_MAX_CATCHUP must be 0..8", {{"SK2_ROLLBACK_MAX_CATCHUP", "9"}});
    with("SK2_ROLLBACK_POLICY must be repeat-last", {{"SK2_ROLLBACK_POLICY", "newest"}});
    with("SK2_ROLLBACK_START_PAUSED must be 0 or 1", {{"SK2_ROLLBACK_START_PAUSED", "yes"}});
    with("needs a paced session", {{"SK2_ROLLBACK_START_PAUSED", "1"}, {"SK2_ROLLBACK_PERIOD_US", "0"}});
    with("SK2_ROLLBACK_RING_MB must be a positive integer", {{"SK2_ROLLBACK_RING_MB", "0"}});
    if (live_variant) { // F6: the live source's startup refusals, then a valid live configuration
        const std::pair<const char*, std::string> live{"SK2_ROLLBACK_SOURCE", "live"};
        with("requires SK2_ROLLBACK_PLAYERS (2..4)", {live});
        with("SK2_ROLLBACK_PLAYERS must be 2..4", {live, {"SK2_ROLLBACK_PLAYERS", "1"}});
        with("SK2_ROLLBACK_PLAYERS must be 2..4", {live, {"SK2_ROLLBACK_PLAYERS", "5"}});
        with("SK2_ROLLBACK_PLAYERS must be 2..4", {live, {"SK2_ROLLBACK_PLAYERS", "two"}});
        with("port 2 is a CPU port with 2 players: its delay must be 0", {live, {"SK2_ROLLBACK_PLAYERS", "2"}, {"SK2_ROLLBACK_DELAY", "0,2,2,0"}});
        with("port 3 is a CPU port with 3 players: its delay must be 0", {live, {"SK2_ROLLBACK_PLAYERS", "3"}, {"SK2_ROLLBACK_DELAY", "2"}});
        with("needs a paced session", {live, {"SK2_ROLLBACK_PLAYERS", "2"}, {"SK2_ROLLBACK_PERIOD_US", "0"}});
        with("SK2_ROLLBACK_ASSIGN must be modal or mirror", {live, {"SK2_ROLLBACK_PLAYERS", "2"}, {"SK2_ROLLBACK_ASSIGN", "ask"}});
        with("SK2_ROLLBACK_FEED must be loopback", {live, {"SK2_ROLLBACK_PLAYERS", "2"}, {"SK2_ROLLBACK_FEED", "network"}});
        with("SK2_ROLLBACK_STICK=canonical is not available", {live, {"SK2_ROLLBACK_PLAYERS", "2"}, {"SK2_ROLLBACK_STICK", "canonical"}});
        with("SK2_ROLLBACK_STICK must be raw", {live, {"SK2_ROLLBACK_PLAYERS", "2"}, {"SK2_ROLLBACK_STICK", "smooth"}});
        with("SK2_ROLLBACK_LOG already exists", {live, {"SK2_ROLLBACK_PLAYERS", "2"}, {"SK2_ROLLBACK_LOG", tape.string()}});
        with("SK2_ROLLBACK_LOG cannot be created", {live, {"SK2_ROLLBACK_PLAYERS", "2"}, {"SK2_ROLLBACK_LOG", (root / "no-such-dir" / "log").string()}});
        require(!sk2::rollback::active(), "a refused live configuration left a session installed");
        for (const char* name : names) unsetenv(name);
        for (const auto& [name, value] : valid({live, {"SK2_ROLLBACK_PLAYERS", "3"}, {"SK2_ROLLBACK_DELAY", "0,2,4,0"},
                                                  {"SK2_ROLLBACK_ASSIGN", "mirror"}, {"SK2_ROLLBACK_LOG", (root / "live.log").string()}}))
            environment(name, value);
        sk2::rollback::start();
        require(sk2::rollback::active(), "a valid live configuration was not installed");
        std::ifstream log(root / "live.log");
        std::string header;
        std::getline(log, header);
        require(header.find("\"format\":\"sk2-session-log\"") != std::string::npos && header.find("\"source\":\"live\"") != std::string::npos &&
                header.find("\"delay\":[0,2,4,0]") != std::string::npos && header.find("\"players\":3") != std::string::npos,
                "the per-tick log has no header for the live session");
        std::filesystem::remove_all(root);
        return;
    }
    // The scripted-source configuration refuses everything that belongs to the live one.
    with("SK2_ROLLBACK_PLAYERS needs SK2_ROLLBACK_SOURCE=live", {{"SK2_ROLLBACK_PLAYERS", "2"}});
    with("SK2_ROLLBACK_ASSIGN needs SK2_ROLLBACK_SOURCE=live", {{"SK2_ROLLBACK_ASSIGN", "mirror"}});
    with("SK2_ROLLBACK_FEED needs SK2_ROLLBACK_SOURCE=live", {{"SK2_ROLLBACK_FEED", "loopback"}});
    with("SK2_ROLLBACK_STICK needs SK2_ROLLBACK_SOURCE=live", {{"SK2_ROLLBACK_STICK", "raw"}});
    with("SK2_ROLLBACK_LOG already exists", {{"SK2_ROLLBACK_LOG", tape.string()}});
    with("SK2_ROLLBACK_LOG cannot be created", {{"SK2_ROLLBACK_LOG", (root / "no-such-dir" / "log").string()}});
    with("must be tape:<path>", {{"SK2_ROLLBACK_SOURCE", "file:" + tape.string()}});
    with("tape does not exist", {{"SK2_ROLLBACK_SOURCE", "tape:" + (root / "missing.tape").string()}});
    attempt("SK2_ROLLBACK_SOURCE is required", {{"SK2_ROLLBACK_SESSION", "1"}, {"SK2_ROLLBACK_TAPE_OUT", (root / "x").string()}});
    attempt("SK2_ROLLBACK_TAPE_OUT is required", {{"SK2_ROLLBACK_SESSION", "1"}, {"SK2_ROLLBACK_SOURCE", "tape:" + tape.string()}});
    with("already exists", {{"SK2_ROLLBACK_TAPE_OUT", tape.string()}});
    // The net feed (SK2_ROLLBACK_FEED=net): its settings are complete and consistent, or the session is refused.
    {
        using Item = std::pair<const char*, std::string>;
        const Item net{"SK2_ROLLBACK_FEED", "net"}, bind{"SK2_ROLLBACK_NET_BIND", "127.0.0.1:47001"},
            peers{"SK2_ROLLBACK_NET_PEERS", "127.0.0.1:47001,127.0.0.1:47002"}, self{"SK2_ROLLBACK_NET_SELF", "0"},
            ports{"SK2_ROLLBACK_NET_PORTS", "0,1,-,-"};
        const auto owners = [](const char* text) { return Item{"SK2_ROLLBACK_NET_PORTS", text}; };
        with("SK2_ROLLBACK_FEED must be loopback or net", {{"SK2_ROLLBACK_FEED", "cable"}});
        for (const char* name : {"SK2_ROLLBACK_NET_BIND", "SK2_ROLLBACK_NET_PEERS", "SK2_ROLLBACK_NET_SELF", "SK2_ROLLBACK_NET_PORTS",
                                 "SK2_ROLLBACK_INPUT_DELAY", "SK2_ROLLBACK_COMMIT_HASH_EVERY", "SK2_ROLLBACK_NET_TIMEOUT_MS", "SK2_ROLLBACK_NET_IMPAIR"})
            with((std::string(name) + " needs SK2_ROLLBACK_FEED=net").c_str(), {{name, "1"}});
        with("requires SK2_ROLLBACK_NET_BIND", {net, peers, self, ports});
        for (const char* address : {"localhost:47001", "127.0.0.1", "127.0.0.256:47001", "127.0.0.1:0", "127.0.0.1:65536", "127.0.1:47001", "1.2.3.4.5:6"})
            with("SK2_ROLLBACK_NET_BIND must be a.b.c.d:port", {net, {"SK2_ROLLBACK_NET_BIND", address}, peers, self, ports});
        with("requires SK2_ROLLBACK_NET_PEERS", {net, bind, self, ports});
        with("SK2_ROLLBACK_NET_PEERS must list 2..4 endpoints", {net, bind, {"SK2_ROLLBACK_NET_PEERS", "127.0.0.1:47001"}, self, ports});
        with("SK2_ROLLBACK_NET_PEERS must list 2..4 endpoints",
             {net, bind, {"SK2_ROLLBACK_NET_PEERS", "127.0.0.1:1,127.0.0.1:2,127.0.0.1:3,127.0.0.1:4,127.0.0.1:5"}, self, ports});
        with("SK2_ROLLBACK_NET_PEERS: entry 1 must be a.b.c.d:port", {net, bind, {"SK2_ROLLBACK_NET_PEERS", "127.0.0.1:47001,otherhost:47002"}, self, ports});
        with("SK2_ROLLBACK_NET_PEERS: entry 1 must be a.b.c.d:port", {net, bind, {"SK2_ROLLBACK_NET_PEERS", "-,-"}, self, ports}); // only the own entry may be -
        with("SK2_ROLLBACK_NET_SELF must be 0..1", {net, bind, peers, ports});
        with("SK2_ROLLBACK_NET_SELF must be 0..1", {net, bind, peers, {"SK2_ROLLBACK_NET_SELF", "2"}, ports});
        with("SK2_ROLLBACK_NET_PORTS must name the owner of each of the four ports", {net, bind, peers, self});
        with("SK2_ROLLBACK_NET_PORTS must name the owner of each of the four ports", {net, bind, peers, self, owners("0,1")});
        with("SK2_ROLLBACK_NET_PORTS must name the owner of each of the four ports", {net, bind, peers, self, owners("0,1,x,-")});
        with("SK2_ROLLBACK_NET_PORTS: port 2 names endpoint 2, there are 2", {net, bind, peers, self, owners("0,1,2,-")});
        with("the owned ports must be the first ones (port 2 follows a port nobody owns)", {net, bind, peers, self, owners("0,-,1,-")});
        with("SK2_ROLLBACK_NET_PORTS: endpoint 1 owns no port", {net, bind, peers, self, owners("0,0,-,-")});
        with("SK2_ROLLBACK_DELAY has no meaning with SK2_ROLLBACK_FEED=net", {net, bind, peers, self, ports, {"SK2_ROLLBACK_DELAY", "2"}});
        with("SK2_ROLLBACK_INPUT_DELAY must be 0..8", {net, bind, peers, self, ports, {"SK2_ROLLBACK_INPUT_DELAY", "9"}});
        with("SK2_ROLLBACK_COMMIT_HASH_EVERY must be 1..255", {net, bind, peers, self, ports, {"SK2_ROLLBACK_COMMIT_HASH_EVERY", "0"}});
        with("SK2_ROLLBACK_COMMIT_HASH_EVERY must be 1..255", {net, bind, peers, self, ports, {"SK2_ROLLBACK_COMMIT_HASH_EVERY", "256"}});
        with("SK2_ROLLBACK_NET_TIMEOUT_MS must be 1000..60000", {net, bind, peers, self, ports, {"SK2_ROLLBACK_NET_TIMEOUT_MS", "500"}});
        for (const char* impair : {"40,15", "40,15,95", "40,x,2", "40,15,2,seed", "-1,15,2", "40,15,2,3,4"})
            with("SK2_ROLLBACK_NET_IMPAIR must be delay_ms,jitter_ms,loss_percent[,seed]", {net, bind, peers, self, ports, {"SK2_ROLLBACK_NET_IMPAIR", impair}});
        with("SK2_ROLLBACK_FEED=net needs a paced session", {net, bind, peers, self, ports, {"SK2_ROLLBACK_PERIOD_US", "0"}});
        with("SK2_ROLLBACK_START_PAUSED is not available with SK2_ROLLBACK_FEED=net", {net, bind, peers, self, ports, {"SK2_ROLLBACK_START_PAUSED", "1"}});
        with("SK2_ROLLBACK_FEED=net needs a window of at least 1", {net, bind, peers, self, ports, {"SK2_ROLLBACK_WINDOW", "0"}});
        const Item live{"SK2_ROLLBACK_SOURCE", "live"};
        with("SK2_ROLLBACK_PLAYERS is 3 but SK2_ROLLBACK_NET_PORTS gives 2 ports an owner", {live, {"SK2_ROLLBACK_PLAYERS", "3"}, net, bind, peers, self, ports});
        require(!sk2::rollback::active(), "a refused net configuration left a session installed");
        if (net_variant) { // a valid net configuration with live devices: the player count follows from the port map
            for (const char* name : names) unsetenv(name);
            for (const auto& [name, value] : valid({live, net, bind, {"SK2_ROLLBACK_NET_PEERS", "-,10.0.0.7:47002,10.0.0.8:47003"}, self, owners("0,1,1,2"),
                                                      {"SK2_ROLLBACK_INPUT_DELAY", "2"}, {"SK2_ROLLBACK_COMMIT_HASH_EVERY", "60"},
                                                      {"SK2_ROLLBACK_NET_IMPAIR", "40,15,2.5"}, {"SK2_ROLLBACK_LOG", (root / "net.log").string()}}))
                environment(name, value);
            sk2::rollback::start();
            require(sk2::rollback::active(), "a valid net configuration was not installed");
            std::ifstream log(root / "net.log");
            std::string header;
            std::getline(log, header);
            // The scheduler is told which ports are somebody else's (1) and which are never predicted (0).
            require(header.find("\"source\":\"live\"") != std::string::npos && header.find("\"delay\":[0,1,1,1]") != std::string::npos &&
                    header.find("\"players\":4") != std::string::npos && header.find("\"feed\":\"net\",\"self\":0,\"endpoints\":3,\"port_owner\":[0,1,1,2]") != std::string::npos &&
                    header.find("\"input_delay\":2,\"hash_every\":60") != std::string::npos, ("the per-tick log has no header for the net session: " + header).c_str());
            std::filesystem::remove_all(root);
            return;
        }
    }
    // Refusals leave nothing installed; a valid configuration installs.
    require(!sk2::rollback::active(), "a refused configuration left a session installed");
    for (const char* name : names) unsetenv(name);
    for (const auto& [name, value] : valid({{"SK2_ROLLBACK_DELAY", "0,3,1,5"}, {"SK2_ROLLBACK_WINDOW", "5"}, {"SK2_ROLLBACK_PERIOD_US", "20000"}}))
        environment(name, value);
    sk2::rollback::start();
    require(sk2::rollback::active(), "a valid configuration was not installed");
    sk2::rollback::Settings direct;
    expect("installed twice", [&] { sk2::rollback::install(direct, nullptr, nullptr); });
    std::filesystem::remove_all(root);
}

// F1 (settings), F2..F7 (runtime refusals): each injected through the fixture hooks, with the exact outcome the design promises.
void rollback_refusals_case(const std::string& script) {
    require(!script.empty(), "--rollback-refusals needs the path of scripts/make-input-tape.py");
    rb_script = script;
    RbSetup setup;
    {   // F1: the environment and settings refusals live in their own process (one session per process).
        const auto executed = rb_exec("--rollback-env", setup.root / "env.log");
        require(executed.code == 0 && executed.output.find("tests passed") != std::string::npos,
                ("the environment refusals failed:\n" + executed.output).c_str());
    }
    {   // F6: the live source's startup refusals and a valid live configuration, in their own process too.
        const auto executed = rb_exec("--rollback-env-live", setup.root / "env-live.log");
        require(executed.code == 0 && executed.output.find("tests passed") != std::string::npos,
                ("the live environment refusals failed:\n" + executed.output).c_str());
    }
    {   // The net feed's startup refusals and a valid net configuration.
        const auto executed = rb_exec("--rollback-env-net", setup.root / "env-net.log");
        require(executed.code == 0 && executed.output.find("tests passed") != std::string::npos,
                ("the net environment refusals failed:\n" + executed.output).c_str());
    }
    const auto blocks = setup.tape("multi");
    const auto& ref_blocks = setup.reference("multi");
    const auto& ref_flip = setup.reference("flip");
    const auto halted = [](const RbResult& result, const std::string& text) {
        require(result.text.at("state") == "halted", "the session did not halt");
        require(result.text.at("error").find(text) != std::string::npos,
                ("the halt text is wrong: \"" + result.text.at("error") + "\", expected it to contain \"" + text + "\"").c_str());
    };

    {   // The ring is refused at boot when it would exceed the cap (12 + 1 slots of 128 KiB exceed 1 MiB).
        const auto capped = setup.run("multi", "d=8 w=12 p=0 cap_mb=1");
        halted(capped, "rollback ring refused: a ring of 13 slots needs");
        require(capped.at("committed_records") == 0 || capped.at("committed_records") <= 1, "a refused ring still ran frames");
    }
    {   // F2: a refused save of a predicted frame: the advance does not run; the run is delay-only for that tick, then continues.
        std::filesystem::path committed;
        const auto result = setup.run("multi", "d=3 w=8 p=0 inject=f2", &committed);
        require(rb_first_difference(ref_blocks, result) < 0 && result.text.at("state") == "done",
                ("F2 changed the committed branch: first difference at frontier " + std::to_string(rb_first_difference(ref_blocks, result)) +
                 ", state " + result.text.at("state") + ", error \"" + result.text.at("error") + "\"").c_str());
        require(result.at("checkpoint_refusals") == 1 && result.at("stalled_ticks") >= 1, "F2 was not a refused save and a stall");
        require(result.text.at("last_refusal") == "fixture precondition", "F2 lost the refusal text");
        require(result.at("committed_ok") == 1 && result.at("unsafe_steps") == 0, "F2 produced an unsafe step");
        rb_check_committed(blocks, committed, rb_frames);
    }
    {   // F3: a guest thread appears (parked where no checkpoint can capture it): a door. The thread set of every older slot is wrong.
        std::filesystem::path committed;
        const auto result = setup.run("multi", "d=3 w=8 p=0 inject=f3 door=10", &committed);
        halted(result, "restore refused: thread set differs");
        // The halt is the accounting here (the correction was needed and refused); the door steps themselves are counted when
        // the session keeps predicting past a door, which the quiet variant below does.
        require(result.at("uncorrectable") == 1 && result.at("committed_ok") == 0, "F3: the door's halt was not accounted as uncorrectable");
        require(result.text.at("error").rfind("uncorrectable misprediction at frame ", 0) == 0, "F3: the halt text is not the contract's");
        const auto records = result.at("committed_records");
        require(records > 10 && records <= rb_frames, "F3: the committed tape lost its truths");
        rb_check_committed(blocks, committed, records);
        // A door nobody mispredicted across: the run completes with the same branch and says it crossed a door.
        std::filesystem::path quiet;
        const auto flat = setup.run("flat", "d=3 w=8 p=0 inject=f3 door=20", &quiet);
        const auto& ref_flat = setup.reference("flat", "spawn=20");
        require(flat.text.at("state") == "done" && rb_first_difference(ref_flat, flat) < 0, "F3 (quiet): the committed branch differs");
        require(flat.at("unsafe_steps") > 0 && flat.at("committed_ok") == 0 && flat.at("uncorrectable") == 0,
                "F3 (quiet): a door crossed while predicting was not reported");
        rb_check_committed(setup.tape("flat"), quiet, rb_frames);
    }
    {   // F4: the correction is refused by the checkpoint core: the session halts with the core's own text. At planning
        // (the dry run) and at the Load itself.
        const auto text = "restore refused: fixture restore precondition";
        const auto plan = setup.run("multi", "d=3 w=8 p=0 inject=f4plan");
        halted(plan, text);
        require(plan.text.at("error").rfind("uncorrectable misprediction at frame ", 0) == 0 && plan.at("restore_refusals") == 0 &&
                plan.at("uncorrectable") == 1, "F4 (planning): wrong accounting");
        const auto load = setup.run("multi", "d=3 w=8 p=0 inject=f4load");
        halted(load, text);
        require(load.text.at("error").rfind("uncorrectable misprediction at frame ", 0) == 0 && load.at("restore_refusals") == 1 &&
                load.at("uncorrectable") == 1, "F4 (load): wrong accounting");
    }
    {   // F5/F6: a hole in the ring. The re-save of the first resimulated frontier is refused; the next misprediction is exactly
        // there. The restore invalidated the stale slot, so the session falls back one slot (a deeper rollback) and stays correct.
        std::filesystem::path committed;
        const auto result = setup.run("flip", "d=3 w=8 p=0 inject=f6", &committed);
        require(result.text.at("state") == "done" && rb_first_difference(ref_flip, result) < 0, "F6 changed the committed branch");
        require(result.at("ring_gaps") == 1 && result.at("deep_rollbacks") >= 1 && result.at("checkpoint_refusals") == 1,
                "F6: the hole was not reported or no deeper rollback was made");
        rb_check_committed(setup.tape("flip"), committed, rb_frames);
        // The same hole with a window exactly D deep: no slot is left within W: halt with the contract's text.
        const auto narrow = setup.run("flip", "d=3 w=3 p=0 inject=f5halt");
        halted(narrow, "no restorable slot within window 3 for frame 12");
        // MUTATION 3: restore leaves the younger slots valid: the stale slot is used and the branch diverges.
        const auto stale = setup.run("flip", "d=3 w=8 p=0 inject=f6 ring_mutation=1");
        require(rb_first_difference(ref_flip, stale) >= 0, "MUTATION 3 (restore without invalidating younger slots) went unnoticed");
        std::cout << "mutation 'restore without invalidating younger slots' (F6 scenario): caught, first differing frontier "
                  << rb_first_difference(ref_flip, stale) << '\n';
    }
    {   // F7: overrun. A fake clock; a depth-8 rollback costs more than a tick. No tick is skipped; a long stall re-anchors the
        // schedule instead of replaying a burst.
        constexpr std::uint64_t period = 33'333'000;
        const auto blocks_run = setup.run("blocks", "d=8 w=8 p=0 period=33333 clock=1 cost=1");
        require(rb_first_difference(ref_blocks, blocks_run) < 0 && blocks_run.at("tick") == rb_frames + 8, "F7 (blocks): a tick was skipped");
        require(blocks_run.at("deadline_misses") >= 1 && blocks_run.at("deadline_resets") == 0, "F7 (blocks): overrun accounting");
        require(blocks_run.ticks.size() == rb_frames + 8, "F7 (blocks): not every tick started");
        const auto base = blocks_run.ticks.front();
        for (std::size_t tick = 0; tick < blocks_run.ticks.size(); ++tick)
            require(blocks_run.ticks[tick] >= base + tick * period, "F7 (blocks): a tick started before its deadline");
        require(blocks_run.ticks.back() < base + (blocks_run.ticks.size() - 1) * period + 25'000'000,
                "F7 (blocks): lateness accumulated instead of recovering onto the grid");
        const auto flip_run = setup.run("flip", "d=8 w=8 p=0 period=33333 clock=1 cost=1");
        require(rb_first_difference(ref_flip, flip_run) < 0 && flip_run.at("tick") == rb_frames + 8, "F7 (flip): a tick was skipped");
        require(flip_run.at("deadline_misses") >= 1 && flip_run.at("deadline_resets") >= 1, "F7 (flip): a permanent overrun did not re-anchor");
    }
}

// Default off: nothing of the session is reachable, the control path reports no `session`.
void rollback_inert_case() {
    require(!sk2::rollback::active() && !sk2::rollback::status().enabled, "a session is active without being installed");
    ck_input_mode = false;
    CkRun run(5000, false, true);
    try {
        ck_step(3);
        nlohmann::json status;
        until_for(3000ms, [&] {
            std::ifstream file(run.status);
            status = nlohmann::json::parse(file, nullptr, false);
            return status.is_object() && status["completed"] == 3 && status["mode"] == "paused";
        }, "the status file never reported the stepped frontier");
        require(!status.contains("session"), "the status reports a session although none is installed");
        require(status["mode"] == "paused" && status["completed"] == 3, "stepping changed with the session code present");
        run.finish();
    } catch (...) { run.abort(); throw; }
    run.cleanup();
}

// ---- the live input source (L2/L3/L4): fake devices behind the session hook, the committed tape judged against what they returned -------
// A live session runs until the fixture quits it (quit_at=N). What its committed tape must hold at tick t is known in advance (A2.4): fresh =
// t != 0, masks 0x0F, errno 0; port p < players = the pad of fake call t, neutral at tick 0 and while that port is detached; ports >= players
// neutral. One fake poll per tick: committed_records (= the sampled ticks) must equal the poll count.
bool rb_frames_equal(const sk2::input::Frame& a, const sk2::input::Frame& b) {
    if (a.fresh != b.fresh || a.present_mask != b.present_mask || a.connected_mask != b.connected_mask) return false;
    for (unsigned pad = 0; pad < 4; ++pad)
        if (a.pads[pad].buttons != b.pads[pad].buttons || a.pads[pad].x != b.pads[pad].x || a.pads[pad].y != b.pads[pad].y ||
            a.pads[pad].error != b.pads[pad].error) return false;
    return true;
}
void rollback_live_case(const std::string& script) {
    require(!script.empty(), "--rollback-live needs the path of scripts/make-input-tape.py");
    rb_script = script;
    RbSetup setup;
    setup.tape("multi"); // the child takes a tape argument; the live source never reads it
    // pumped: the devices are read by a producer thread (pump=thread). block_from..block_to: that thread is held inside the device
    // read from tick block_from (whose own read was published) to tick block_to: the ticks in between find no newer snapshot, so
    // the pads HOLD the values of tick block_from while that snapshot is at most 250 ms old (7 ticks of 33.333 ms) and are
    // neutral after that.
    struct Expect { unsigned players; long long detach_port; std::uint64_t from, to; std::uint64_t block_from = UINT64_MAX, block_to = 0; bool pumped = false; };
    constexpr std::uint64_t hold_ticks = 7;
    const auto expected = [](const Expect& e, std::uint64_t t) {
        sk2::input::Frame frame;
        frame.fresh = t != 0;
        frame.present_mask = frame.connected_mask = 0xF;
        if (t == 0) return frame;
        std::uint64_t device = t;
        if (t > e.block_from && t < e.block_to) {
            if (t - e.block_from > hold_ticks) return frame;
            device = e.block_from;
        }
        const auto source = rb_frame("multi", device);
        for (unsigned port = 0; port < e.players; ++port) {
            if (static_cast<long long>(port) == e.detach_port && t >= e.from && t < e.to) continue;
            frame.pads[port] = source.pads[port];
            frame.pads[port].error = 0;
        }
        return frame;
    };
    struct Live { RbResult result; std::filesystem::path committed; };
    const auto live = [&](const std::string& options) {
        Live run;
        run.result = setup.run("multi", "source=live " + options, &run.committed);
        return run;
    };
    // The committed tape against the expectation; `why` names the first difference.
    const auto judge = [&](const Live& run, const Expect& e, std::string& why) {
        std::vector<sk2::input::Frame> frames;
        std::string error;
        if (!sk2::input::load_tape(run.committed, rb_identity(), false, 0, frames, error)) { why = "the committed tape does not load: " + error; return false; }
        if (frames.size() < 40) { why = "only " + std::to_string(frames.size()) + " committed records"; return false; }
        if (!e.pumped && run.result.at("committed_records") != run.result.at("sampler_calls")) {
            why = "polls " + std::to_string(run.result.at("sampler_calls")) + " != sampled ticks " + std::to_string(run.result.at("committed_records"));
            return false;
        }
        for (std::uint64_t t = 0; t < frames.size(); ++t)
            if (!rb_frames_equal(frames[static_cast<std::size_t>(t)], expected(e, t))) { why = "record " + std::to_string(t) + " differs from the fake devices"; return false; }
        return true;
    };
    const auto accepted = [&](const Live& run, const Expect& e, const char* what) {
        std::string why;
        require(judge(run, e, why), (std::string(what) + ": " + why).c_str());
    };
    const auto done = [](const Live& run, const char* what) {
        require(run.result.text.at("state") == "stopped" && run.result.text.at("error").empty() && run.result.at("committed_ok") == 1,
                (std::string(what) + ": the live session did not end stopped and clean").c_str());
    };
    int ids = 0;
    const auto reference_of = [&](const Live& run, std::uint64_t frames) {
        const auto id = std::to_string(++ids);
        const auto out = setup.root / ("liveref-" + id + ".txt");
        const auto executed = rb_exec("--rollback-child scenario=ref out=" + out.string() + " tape=" + run.committed.string() +
                                      " tape_out=" + (setup.root / ("unused-" + id)).string() + " frames=" + std::to_string(frames),
                                      setup.root / ("liveref-" + id + ".log"));
        require(executed.code == 0, ("the reference replay of a committed live tape failed:\n" + executed.output).c_str());
        return rb_parse(out);
    };

    // F2 + L4: one sample per tick, per port, from the right slot; the log agrees with the status counters.
    {
        const auto log = setup.root / "f2.log";
        const auto run = live("players=3 d=0,3,1,0 quit_at=90 p=0 log=" + log.string());
        done(run, "F2");
        accepted(run, {3, -1, 0, 0}, "F2");
        const auto& r = run.result;
        require(r.at("rollbacks") > 0 && r.at("pad_mispredictions_0") == 0 && r.at("pad_mispredictions_3") == 0 &&
                r.at("pad_mispredictions_1") > 0 && r.at("pad_mispredictions_2") > 0,
                "F2: rollbacks must come from the delayed ports only (the local port and the CPU port never mispredict)");
        // The per-tick log: a header, then one line per finished tick; its sums are the status counters.
        std::ifstream in(log);
        std::string line;
        std::getline(in, line);
        const auto header = nlohmann::json::parse(line);
        require(header["format"] == "sk2-session-log" && header["version"] == 1 && header["players"] == 3 && header["delay"] == nlohmann::json::array({0, 3, 1, 0}),
                "F2: the per-tick log header is wrong");
        std::uint64_t ticks = 0, depth = 0, resim = 0, stalls = 0, misses = 0, rollbacks = 0;
        bool saw_end = false;
        nlohmann::json end;
        while (std::getline(in, line)) {
            const auto row = nlohmann::json::parse(line);
            if (row.contains("type") && row["type"] == "end") { saw_end = true; end = row; continue; }
            require(row["t"] == ticks, "F2: the per-tick log skips or repeats a tick");
            ++ticks;
            depth += row["depth"].get<std::uint64_t>();
            resim += row["resim"].get<std::uint64_t>();
            stalls += row["stall"].get<std::uint64_t>();
            misses += row["miss"].get<std::uint64_t>();
            rollbacks += row["depth"].get<std::uint64_t>() > 0 ? 1 : 0;
            require(row.contains("head") && row.contains("late_ns") && row.contains("sample_ns") && row.contains("work_ns") &&
                    row.contains("tail_ns") && row.contains("aqcall_ns") && row.contains("twr_ns"), "F2: a log line lacks a field");
        }
        // The last line holds the session totals, which include the tick that was in flight when the fixture quit (it has no line of its own):
        // every per-tick sum equals the total, except for that one tick.
        require(saw_end && end["ticks"] == r.at("tick") && end["rollbacks"] == r.at("rollbacks") && end["resim_frames"] == r.at("resim_frames") &&
                end["hidden_frames"] == r.at("hidden_frames") && end["stalled_ticks"] == r.at("stalled_ticks") && end["deadline_misses"] == r.at("deadline_misses"),
                "F2: the log's closing totals differ from the status");
        const std::uint64_t in_flight = r.at("rollbacks") - rollbacks;
        require(ticks == r.at("tick") && ticks == r.at("log_ticks") && ticks + 1 >= r.at("sampler_calls") && in_flight <= 1 &&
                (in_flight == 0) == (depth == r.at("resim_frames")) && depth <= r.at("resim_frames") && resim <= r.at("hidden_frames") &&
                stalls <= r.at("stalled_ticks") && r.at("stalled_ticks") - stalls <= 1 && misses == r.at("deadline_misses"),
                "F2: the per-tick log does not add up to the status counters");
    }
    // F3: the committed branch of a live session is a function of its committed tape: a straight replay of that tape reaches the same state
    // at every frontier the session committed.
    for (const auto& [spec, players] : std::initializer_list<std::pair<const char*, unsigned>>{{"0,0,0,0", 2}, {"0,3,1,0", 3}, {"2,0,0,0", 2}, {"3,3,3,3", 4}}) {
        const auto delay = rb_delays(spec);
        const auto run = live("players=" + std::to_string(players) + " d=" + spec + " quit_at=70 p=0");
        done(run, spec);
        accepted(run, {players, -1, 0, 0}, spec);
        const auto& session = run.result;
        const auto reference = reference_of(run, session.at("committed_records"));
        const auto where = rb_first_difference(reference, session, 70 - rb_max(delay));
        require(where < 0, (std::string("F3: the live session's committed branch differs from the replay of its tape at frontier ") +
                            std::to_string(where) + " with D=" + spec).c_str());
        if (rb_max(delay) > 0) require(session.at("rollbacks") > 0, "F3: a delayed live session never rolled back");
        else require(session.at("rollbacks") == 0 && session.at("checkpoints") == 0, "F3: a no-delay live session used the ring");
    }
    // F4: pause, a refused save (stall) and back-to-back late ticks never skip or duplicate a sample.
    {
        const auto paused = live("players=3 d=0,3,1,0 quit_at=90 p=0 inject=pause");
        done(paused, "F4 pause");
        accepted(paused, {3, -1, 0, 0}, "F4 pause");
        const auto stalled = live("players=3 d=0,3,1,0 quit_at=90 p=0 inject=f2");
        done(stalled, "F4 stall");
        accepted(stalled, {3, -1, 0, 0}, "F4 stall");
        require(stalled.result.at("stalled_ticks") >= 1 && stalled.result.at("checkpoint_refusals") >= 1, "F4: the injected save refusal did not stall a tick");
        const auto late = live("players=3 d=0,3,1,0 quit_at=90 p=0 clock=1 cost=1 period=1000");
        done(late, "F4 overrun");
        accepted(late, {3, -1, 0, 0}, "F4 overrun");
        require(late.result.at("deadline_misses") > 10, "F4: the fake clock did not make ticks late");
    }
    // F5: a detached slot samples neutral for exactly its ticks; its counter is the span; the other ports are untouched; the stream resumes.
    {
        const auto run = live("players=3 d=0,3,1,0 quit_at=60 p=0 detach=1:12:20");
        done(run, "F5");
        accepted(run, {3, 1, 12, 20}, "F5");
        require(run.result.at("port_detached_ticks_1") == 8 && run.result.at("port_detached_ticks_0") == 0 &&
                run.result.at("port_detached_ticks_2") == 0 && run.result.at("port_attached_1") == 1,
                "F5: the detached-tick counters are wrong");
    }
    // F6 lives in --rollback-refusals (--rollback-env-live). F7: the two live-source mutations are each caught by the F2 criteria.
    for (const unsigned mutation : {6u, 7u}) {
        const auto run = live("players=3 d=0,3,1,0 quit_at=60 p=0 mutation=" + std::to_string(mutation));
        std::string why;
        require(!judge(run, {3, -1, 0, 0}, why), ("F7: live mutation " + std::to_string(mutation) + " was not caught").c_str());
        std::cout << "live mutation " << (mutation == 6 ? "'the wrong slot for every port'" : "'two polls in one tick'") << ": caught (" << why << ")\n";
    }
    // F8: with the assignment modal the session asks the frontend once, runs no tick and samples nothing until it is ready, then tick 0 polls first.
    {
        const auto run = live("players=2 d=0,3,0,0 quit_at=60 p=0 assign=modal");
        done(run, "F8");
        accepted(run, {2, -1, 0, 0}, "F8");
        require(run.result.at("assign_requests") == 1, "F8: the frontend was not asked exactly once");
    }
    // F9: the product's arrangement. Another thread reads the devices (the frontend's main loop) and the ticks copy what it
    // published. The criteria of F2, F5 and F8 hold unchanged, not one call into the device layer comes from a tick, and no tick
    // finds a repeated or stale snapshot.
    {
        const auto log = setup.root / "f9.log";
        const auto run = live("players=3 d=0,3,1,0 quit_at=90 p=0 pump=thread log=" + log.string());
        done(run, "F9");
        accepted(run, {3, -1, 0, 0, UINT64_MAX, 0, true}, "F9");
        const auto& r = run.result;
        require(r.at("dev_published") == 1 && r.at("dev_calls_off_producer") == 0 && r.at("dev_gate_timed_out") == 0,
                "F9: a tick called the device layer although another thread reads the devices");
        require(r.at("dev_repeated_ticks") == 0 && r.at("dev_stale_ticks") == 0 && r.at("dev_unpublished_ticks") == 0 &&
                r.at("dev_publications") >= r.at("tick") && r.at("dev_described") == 1 && r.at("dev_slow_samples") == 0,
                "F9: the published devices were not found fresh by every tick");
        std::ifstream in(log);
        std::string line;
        std::getline(in, line);
        require(nlohmann::json::parse(line).contains("wall_ms"), "F9: the log header has no wall clock");
        std::uint64_t rows = 0, wall = 0;
        while (std::getline(in, line)) {
            const auto row = nlohmann::json::parse(line);
            if (row.contains("type")) continue;
            require(row.contains("wall_ms") && row["wall_ms"].get<std::uint64_t>() >= wall && row["wall_ms"].get<std::uint64_t>() > 1'600'000'000'000ull &&
                    row["snap"] == 0 && row.contains("snap_age_us"), "F9: a log line lacks the wall clock or reports a snapshot that is not fresh");
            wall = row["wall_ms"].get<std::uint64_t>();
            ++rows;
        }
        require(rows == r.at("tick"), "F9: the log does not hold one line per tick");

        const auto detached = live("players=3 d=0,3,1,0 quit_at=60 p=0 detach=1:12:20 pump=thread");
        done(detached, "F9 detach");
        accepted(detached, {3, 1, 12, 20, UINT64_MAX, 0, true}, "F9 detach");
        require(detached.result.at("port_detached_ticks_1") == 8 && detached.result.at("port_detached_ticks_0") == 0 &&
                detached.result.at("dev_calls_off_producer") == 0, "F9: a detached slot is not counted as with the tick's own read");

        const auto modal = live("players=2 d=0,3,0,0 quit_at=60 p=0 assign=modal pump=thread");
        done(modal, "F9 modal");
        accepted(modal, {2, -1, 0, 0, UINT64_MAX, 0, true}, "F9 modal");
        require(modal.result.at("assign_requests") == 1 && modal.result.at("dev_calls_off_producer") == 0,
                "F9: the assignment was not asked for exactly once, by the producer");
        std::cout << "live source, devices published by another thread: tape as sampled (" << r.at("tick") << " ticks, " << r.at("dev_publications")
                  << " publications), detach and assignment as before, 0 device calls from a tick\n";
    }
    // F10: the producer is held INSIDE the device read from tick 30 to tick 80 (1.67 s of session time), as a lock of the device
    // layer held it for 1.47 s on a player's PC. Every tick runs on its deadline and none waits: ticks 31..37 hold the pads of tick
    // 30 (the snapshot is at most 233 ms old), ticks 38..79 read neutral (older than 250 ms), tick 80 is live again. The counters
    // and the per-tick log say exactly that.
    {
        const auto log = setup.root / "f10.log";
        const auto run = live("players=3 d=0,3,1,0 quit_at=110 p=0 pump=thread clock=1 cost=1 period=33333 block=30:80 log=" + log.string());
        done(run, "F10");
        accepted(run, {3, -1, 0, 0, 30, 80, true}, "F10");
        const auto& r = run.result;
        require(r.at("dev_gate_timed_out") == 0, "F10: a tick waited for the producer that was held in the device read");
        require(r.at("dev_calls_off_producer") == 0, "F10: a tick called the device layer");
        require(r.at("dev_repeated_ticks") == hold_ticks && r.at("dev_stale_ticks") == 80 - 30 - 1 - hold_ticks && r.at("dev_unpublished_ticks") == 0,
                ("F10: the counters do not say 7 held and 42 neutral ticks: repeated " + std::to_string(r.at("dev_repeated_ticks")) + ", stale " +
                 std::to_string(r.at("dev_stale_ticks"))).c_str());
        require(r.at("dev_slow_reads") >= 1 && r.at("dev_read_max_us") >= 49 * 33333 && r.at("dev_gap_max_us") >= 49 * 33333,
                "F10: the held device read is not reported as slow");
        require(r.at("dev_slow_samples") == 0 && r.at("dev_sample_max_us") == 0 && r.at("deadline_misses") == 0,
                "F10: a tick's sample step took time, or a tick missed its deadline");
        for (std::size_t t = 1; t < r.ticks.size(); ++t)
            require(r.ticks[t] - r.ticks[t - 1] == 33'333'000ull, ("F10: tick " + std::to_string(t) + " did not start one period after the one before").c_str());
        std::ifstream in(log);
        std::string line;
        std::getline(in, line);
        while (std::getline(in, line)) {
            const auto row = nlohmann::json::parse(line);
            if (row.contains("type")) continue;
            const std::uint64_t t = row["t"].get<std::uint64_t>();
            const unsigned want = t > 30 && t < 80 ? (t - 30 <= hold_ticks ? 1u : 2u) : 0u;
            require(row["snap"] == want && (want == 0 || row["snap_age_us"] == (t - 30) * 33333) && row["sample_ns"] == 0,
                    ("F10: the log line of tick " + std::to_string(t) + " does not report its snapshot: " + line).c_str());
        }
        std::cout << "live source, the device read held for 50 ticks: every tick on its deadline, " << r.at("dev_repeated_ticks")
                  << " ticks held the last inputs, " << r.at("dev_stale_ticks") << " read neutral, then live again; device read max "
                  << r.at("dev_read_max_us") / 1000 << " ms (session clock), sample step max " << r.at("dev_sample_max_us") << " us\n";
    }
    // F11: the board itself, and real time. (a) What is published is what is read, also while a writer publishes as fast as it can:
    // every copy is whole. (b) A producer thread at 1 ms and a tick loop at 33.3 ms, on the real clock; the device read then blocks
    // for 2 s. The loop keeps its pace, no sample takes long, the pad holds its last value for about 250 ms, then reads neutral, and
    // is live again when the read returns.
    {
        using sk2::rollback::DeviceBoard;
        using sk2::rollback::DeviceSnapshot;
        DeviceBoard board;
        DeviceSnapshot in, out;
        require(board.read(out) == DeviceBoard::Read::none, "F11: an empty board was read");
        in.pad[0] = {0xFFFF, -128, 127};
        in.pad[3] = {0x8001, -1, 1};
        in.attached = 0x05; in.layer = true; in.captured = true; in.sequence = 7; in.time_ns = 0x0123456789ABCDEFull; in.read_ns = 42;
        board.publish(in);
        require(board.read(out) == DeviceBoard::Read::fresh && out.pad[0].buttons == 0xFFFF && out.pad[0].x == -128 && out.pad[0].y == 127 &&
                out.pad[3].buttons == 0x8001 && out.pad[3].x == -1 && out.pad[3].y == 1 && out.pad[1].buttons == 0 && out.attached == 0x05 &&
                out.layer && out.captured && out.sequence == 7 && out.time_ns == 0x0123456789ABCDEFull && out.read_ns == 42,
                "F11: a snapshot did not survive the board");
        std::atomic<bool> stop{false};
        std::thread writer([&] {
            DeviceSnapshot next;
            for (std::uint64_t n = 8; !stop.load(); ++n) {
                const auto value = static_cast<std::uint16_t>(n * 40503u);
                for (auto& pad : next.pad) pad = {value, static_cast<std::int8_t>(value), static_cast<std::int8_t>(value >> 8)};
                next.sequence = n; next.time_ns = n * 3; next.read_ns = n * 5; next.layer = true;
                board.publish(next);
            }
        });
        std::uint64_t whole = 0, busy = 0, last = 7;
        for (unsigned n = 0; n < 2'000'000; ++n) {
            DeviceSnapshot copy;
            const auto read = board.read(copy);
            if (read == DeviceBoard::Read::busy) { ++busy; continue; }
            const auto value = static_cast<std::uint16_t>(copy.sequence * 40503u);
            bool same = copy.sequence >= last && (copy.sequence == 7 || (copy.time_ns == copy.sequence * 3 && copy.read_ns == copy.sequence * 5));
            if (copy.sequence != 7) for (const auto& pad : copy.pad) same = same && pad.buttons == value && pad.x == static_cast<std::int8_t>(value) && pad.y == static_cast<std::int8_t>(value >> 8);
            if (!same) { stop.store(true); writer.join(); require(false, "F11: a torn snapshot, or one older than the read before, was read from the board"); }
            last = copy.sequence;
            ++whole;
        }
        stop.store(true);
        writer.join();
        require(whole > 0 && last > 7, "F11: the reader never saw the writer's snapshots");
        std::cout << "device board under a writer that never pauses: " << whole << " whole copies in order, " << busy << " reads gave up (4 attempts each), 0 torn or out of order\n";

        struct Blocking final : sk2::rollback::DeviceSampler {
            std::atomic<bool> block{false};
            std::atomic<int> value{1};
            bool sample(unsigned count, sk2::rollback::PadInput* pads) noexcept override {
                if (block.exchange(false)) std::this_thread::sleep_for(2000ms); // the device layer's lock, held by somebody else
                for (unsigned slot = 0; slot < count; ++slot) pads[slot] = {0x8000, static_cast<std::int8_t>(value.load()), 0};
                return true;
            }
        };
        auto owned = std::make_unique<Blocking>();
        Blocking& device = *owned;
        sk2::rollback::LiveSource source(1u, std::move(owned), nullptr, 0u, true);
        std::atomic<bool> producer_stop{false};
        std::thread producer([&] {
            while (!producer_stop.load()) { source.produce(); std::this_thread::sleep_for(1ms); }
        });
        while (source.stats().publications == 0) std::this_thread::sleep_for(1ms);
        const auto period = 33333us;
        const auto begin = std::chrono::steady_clock::now();
        auto deadline = begin;
        std::uint64_t worst_ns = 0, total_ns = 0, held = 0, neutral = 0, wrong = 0;
        std::int64_t late_ns = 0;
        int held_value = 0; // the pad of the tick before, while it is not neutral: what a repeated snapshot must still say
        const unsigned ticks = 120, block_at = 20;
        for (unsigned tick = 1; tick <= ticks; ++tick) {
            std::this_thread::sleep_until(deadline);
            late_ns = std::max<std::int64_t>(late_ns, std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - deadline).count());
            if (tick == block_at) device.block.store(true);
            sk2::input::Frame frame;
            const auto before = std::chrono::steady_clock::now();
            source.sample(tick, frame);
            const auto took = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - before).count());
            worst_ns = std::max(worst_ns, took);
            total_ns += took;
            const auto pad = sk2::rollback::pad_of(frame, 0);
            const auto found = source.stats().found;
            if (found == sk2::rollback::LiveSource::Found::stale) { ++neutral; if (pad.buttons != 0 || pad.x != 0) ++wrong; }
            else if (found == sk2::rollback::LiveSource::Found::repeated) { ++held; if (pad.buttons != 0x8000 || pad.x != held_value) ++wrong; }
            else if (pad.buttons != 0x8000 || (pad.x != static_cast<std::int8_t>(tick) && pad.x != static_cast<std::int8_t>(tick - 1))) ++wrong;
            if (found != sk2::rollback::LiveSource::Found::stale) held_value = pad.x;
            device.value.store(static_cast<int>(tick) + 1); // the device moves on; the next tick must see it, unless the read is blocked
            deadline += period;
        }
        const auto last_found = source.stats().found;
        producer_stop.store(true);
        producer.join();
        const auto stats = source.stats();
        std::cout << "live source in real time, the device read blocked for 2 s: " << ticks << " ticks at 33.3 ms, latest start " << late_ns / 1000
                  << " us after its deadline; sample step max " << worst_ns / 1000 << " us, total " << total_ns / 1000 << " us; " << stats.repeated_ticks
                  << " ticks held the last input, " << stats.stale_ticks << " read neutral; device read max " << stats.read_max_ns / 1'000'000
                  << " ms, longest gap between publications " << stats.gap_max_ns / 1'000'000 << " ms\n";
        require(wrong == 0, "F11: a tick read something else than the live, the held or the neutral pad");
        require(worst_ns < 100'000'000ull && total_ns < 200'000'000ull, "F11: the tick's sample step waited while the device read was blocked");
        require(late_ns < 150'000'000, "F11: the tick loop lost its pace while the device read was blocked");
        require(stats.stale_ticks >= 40 && stats.stale_ticks <= 60 && held >= 5 && stats.repeated_ticks <= 16 && neutral == stats.stale_ticks,
                "F11: the pad did not hold for about 250 ms and then read neutral for the rest of the 2 s");
        require(stats.slow_reads >= 1 && stats.read_max_ns >= 1'900'000'000ull && stats.gap_max_ns >= 1'900'000'000ull && stats.unpublished_ticks == 0,
                "F11: the blocked device read is not reported");
        require(last_found == sk2::rollback::LiveSource::Found::fresh, "F11: the source did not come back when the device read returned");
    }
}

// The product control path: pause and continue work during a session, everything else is refused with a reason.
// scenario: "full" (pause, continue, complete), "quit-running" (the control file's quit while the session runs) or "quit-paused" (quit at a
// paused frontier of a session); both quits must leave through the normal shutdown with the committed tape finalised.
void rollback_control_case(const std::string& script_argument, const std::string& tape_tool, const std::string& scenario) {
    require(!script_argument.empty() && !tape_tool.empty(), "--rollback-control needs the paths of scripts/frame-step.py and scripts/make-input-tape.py");
    const std::filesystem::path script(script_argument);
    bool quit_scenario = false;
    rb_script = tape_tool;
    RbSetup setup;
    const auto tape = setup.tape("multi");
    std::vector<sk2::input::Frame> frames = rb_load(tape);
    environment("SK2_ROLLBACK_SESSION", "1");
    rb_inject = "hold";
    ck_input_mode = true;
    sk2::rollback::Settings settings;
    settings.delay = {0, 3, 1, 8};
    settings.window = 8;
    settings.period_us = 0;
    settings.predict_from = 0;
    settings.start_paused = true;
    settings.tape_out = setup.root / "committed.tape";
    sk2::rollback::TestHooks hooks;
    hooks.before_event = rb_before_event;
    sk2::rollback::install(settings, std::make_unique<sk2::rollback::ScriptedSource>(frames), &hooks);
    CkRun run(5000, false, true);
    try {
        std::string error;
        require(sk2::rollback::begin_installed(rb_identity(), 0, error), error.c_str());
        step::wake();
        const auto tool = [&](const std::string& arguments, int expected, const char* text = nullptr) {
            const auto result = ck_tool(script, run, arguments);
            if (result.code != expected || (text && result.err.find(text) == std::string::npos))
                throw std::runtime_error("frame-step.py " + arguments + " exited " + std::to_string(result.code) + ": " + result.err +
                                         result.out);
            return result;
        };
        const auto status = [&] { return nlohmann::json::parse(tool("status", 0).out); };
        until_for(10000ms, [&] { return sk2::rollback::status().state == "paused"; }, "the session did not start paused");
        auto value = status();
        require(value["mode"] == "paused" && value["session"]["state"] == "paused" && value["session"]["delay"] == nlohmann::json::array({0, 3, 1, 8}) &&
                value["session"]["window"] == 8 && value["session"]["enabled"] == true, "the session status is wrong at start");
        // Everything that would move the machine behind the session's back is refused, with the reason.
        tool("step 1", 2, "rollback session active: step is not available");
        tool("checkpoint", 2, "rollback session active: checkpoint is not available");
        tool("restore", 2, "rollback session active: restore is not available");
        tool("override 5 1 --neutral", 2, "rollback session active: input_override is not available");
        tool("override-clear", 2, "rollback session active: input_clear is not available");
        require(sk2::rollback::status().tick == 0 && step::counters_get().completed == 0, "a refused command moved the session");
        tool("continue", 0);
        until_for(20000ms, [&] { return rb_hold.load(); }, "the session did not reach the hold");
        value = status();
        require(value["mode"] == "stepping" && value["session"]["state"] == "running", "a running session is not reported running");
        if (scenario == "quit-running") {
            tool("--wait none quit", 0);
            // The coordinator is inside a hook (held at frame 20, between a save and the next event) and the quit comes from the control thread:
            // unwinding the guests now is the use-after-free of a checkpoint save reading their contexts (a real game segfaulted in thread_save).
            // The quit must wait for the coordinator's next quiescent point, i.e. for the hold to end.
            std::this_thread::sleep_for(400ms);
            require(!exited.load() && rb_hold.load(), "a quit from outside the guest threads unwound the guests while the coordinator was inside a hook");
            rb_hold.store(false);
            until_for(20000ms, [] { return exited.load(); }, "quit did not reach the runtime from a running session");
            quit_scenario = true;
        } else {
            tool("--wait ack pause", 0);
            rb_hold.store(false);
            until_for(20000ms, [&] { return sk2::rollback::status().state == "paused" && step::status().paused; }, "the session did not pause");
            const auto paused = sk2::rollback::status();
            require(paused.tick == 21 && paused.head == 21, "pause was not honoured at the tick boundary");
            value = status();
            require(value["mode"] == "paused" && value["session"]["tick"] == 21 && value["session"]["head"] == 21 &&
                    value["session"]["rollbacks"].get<std::uint64_t>() > 0 && value["session"]["committed_ok"] == true &&
                    value["session"]["depth_histogram"].is_array(), "the paused session status is wrong");
            std::this_thread::sleep_for(100ms);
            require(sk2::rollback::status().tick == 21, "a paused session kept running");
            if (scenario == "quit-paused") {
                tool("--wait none quit", 0);
                until_for(20000ms, [] { return exited.load(); }, "quit did not reach the runtime from a paused session");
                quit_scenario = true;
            } else {
                tool("--wait ack continue", 0);
                until_for(60000ms, [] { return exited.load() || sk2::rollback::status().state == "done"; }, "the session did not complete");
            }
        }
        run.finish();
        require(!guest_failed.load(), "a fixture guest failed");
    } catch (...) { run.abort(); throw; }
    sk2::input::stop();
    require(sk2::input::result().ok, "the committed tape did not finalize");
    const auto final_status = sk2::rollback::status();
    if (quit_scenario) {
        require(final_status.state == "stopped" && final_status.committed_ok && final_status.committed_records >= 20 &&
                final_status.committed_records < rb_frames, "a quit session did not end stopped with its committed prefix");
        // The quit landed while the coordinator was about to save: that save, and everything after it, must not see a refusal (a real game's
        // quit turned into a "door" and cleared committed_ok when the pending quit was visible to the checkpoint's quiescence test).
        require(final_status.checkpoint_refusals == 0 && final_status.restore_refusals == 0 && final_status.unsafe_steps == 0,
                "a quit made the session refuse a checkpoint or count an unsafe step");
    } else {
        require(final_status.state == "done" && final_status.committed_records == rb_frames && final_status.committed_ok,
                "the controlled session did not complete cleanly");
    }
    run.cleanup();
}
}

namespace ultramodern {
void quit() {
    if (frame_step::defer_quit()) return; // as ultramodern::quit() in librecomp (the forced fallback is not needed by a fixture)
    exited.store(true); frame_step::wake(); frame_step::wake_threads();
}
bool is_game_started() { return false; } // the controller thread installs its SIGTERM/SIGINT handlers only once a real game runs
void send_si_message() { enqueue_external_message_src(si_queue, 1, false, EventMessageSource::Si); }
}
void run_thread_function(std::uint8_t* rdram, std::uint64_t entrypoint, std::uint64_t, std::uint64_t) {
    try {
        if (entrypoint == 1) idle_guest(rdram);
        else if (entrypoint == 2) {
            if (polling_fixture) polling_main_guest(rdram);
            else if (audit_fixture) audit_main_guest(rdram);
            else if (ck_fixture) ck_run(rdram, 2);
            else main_guest(rdram);
        } else if (entrypoint == 3) polling_service_guest(rdram);
        else if (entrypoint == 4) nested_poll_guest(rdram);
        else if (entrypoint == 5) audit_recv_guest(rdram);
        else if (entrypoint == 6) audit_send_guest(rdram);
        else if (entrypoint == 7) audit_plain_guest(rdram);
        else if (entrypoint >= 8 && entrypoint <= 11) ck_run(rdram, entrypoint);
        else throw std::runtime_error("unknown fixture guest entrypoint");
    } catch (const ultramodern::thread_terminated&) { throw; }
    catch (const std::exception& error) {
        std::cerr << "fixture guest: " << error.what() << '\n';
        guest_failed.store(true);
        ultramodern::quit();
        throw ultramodern::thread_terminated{};
    }
}
int main(int argc, char** argv) {
    try {
        rb_self = argv[0];
        const std::string mode = argc > 1 ? argv[1] : "runtime";
        if (mode == "--overflow") negative_case(true);
        else if (mode == "--lifetime") negative_case(false);
        else if (mode == "--protocol") protocol_case();
        else if (mode == "--protocol-fatal") protocol_case(true);
        else if (mode == "--default-off") default_case();
        else if (mode == "--site-audit") site_audit_case();
        else if (mode == "--site-audit-protocol") site_audit_protocol_case();
        else if (mode == "--checkpoint") checkpoint_case();
        else if (mode == "--checkpoint-refusals") checkpoint_refusals_case();
        else if (mode == "--checkpoint-quit") checkpoint_quit_case();
        else if (mode == "--checkpoint-watchdog") checkpoint_watchdog_case();
        else if (mode == "--checkpoint-protocol") checkpoint_protocol_case();
        else if (mode == "--checkpoint-site-audit") checkpoint_site_audit_case();
        else if (mode == "--checkpoint-heap") checkpoint_heap_case();
        else if (mode == "--checkpoint-counters") checkpoint_counters_case();
        else if (mode == "--checkpoint-control") checkpoint_control_case(argc > 2 ? argv[2] : "");
        else if (mode == "--checkpoint-override") checkpoint_override_case(argc > 2 ? argv[2] : "");
        else if (mode == "--checkpoint-timing") checkpoint_timing_case(false);
        else if (mode == "--checkpoint-lean") checkpoint_timing_case(true);
        else if (mode == "--checkpoint-hidden") checkpoint_hidden_case(argc > 2 ? argv[2] : "");
        else if (mode == "--checkpoint-ring") checkpoint_ring_case();
        else if (mode == "--checkpoint-ring-run") checkpoint_ring_run(argc > 2 && std::string(argv[2]) == "mutate");
        else if (mode == "--rollback-session") rollback_session_case(argc > 2 ? argv[2] : "");
        else if (mode == "--rollback-refusals") rollback_refusals_case(argc > 2 ? argv[2] : "");
        else if (mode == "--rollback-control") rollback_control_case(argc > 2 ? argv[2] : "", argc > 3 ? argv[3] : "", argc > 4 ? argv[4] : "full");
        else if (mode == "--rollback-live") rollback_live_case(argc > 2 ? argv[2] : "");
        else if (mode == "--rollback-env") rollback_env_child(false);
        else if (mode == "--rollback-env-live") rollback_env_child(true);
        else if (mode == "--rollback-env-net") rollback_env_child(false, true);
        else if (mode == "--rollback-inert") rollback_inert_case();
        else if (mode == "--rollback-child") {
            for (int index = 2; index < argc; ++index) {
                const std::string argument = argv[index];
                const auto equals = argument.find('=');
                require(equals != std::string::npos, "a rollback child argument needs key=value");
                rb_kv[argument.substr(0, equals)] = argument.substr(equals + 1);
            }
            rollback_child();
        }
        else if (mode == "--finish-after-drain") runtime_case(true);
        else if (mode == "--polling") polling_case();
        else if (mode == "--replay-service") {
            std::vector<std::uint8_t> rdram(65536);
            step::enable(true); configure_input(); controller_checks(rdram.data(), true);
        } else runtime_case();
        std::cout << "frame-step " << mode << " tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "frame-step test: " << error.what() << '\n';
        return 1;
    }
}
