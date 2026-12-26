#include <thread>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <variant>
#include <unordered_map>
#include <utility>
#include <mutex>
#include <queue>
#include <cstring>
#include <array>
#include <optional>

#include "blockingconcurrentqueue.h"

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/extensions.h"

#include "ultramodern/rsp.hpp"
#include "ultramodern/renderer_context.hpp"
#include "ultramodern/scheduler_observer.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/checkpoint.hpp"

static ultramodern::events::callbacks_t events_callbacks{};

void ultramodern::events::set_callbacks(const ultramodern::events::callbacks_t& callbacks) {
    events_callbacks = callbacks;
}

struct SpTaskAction {
    OSTask task;
};

// Keep uninstrumented dispatch alternatives free of diagnostic metadata copies.
struct ObservedSpTaskAction : SpTaskAction {
    ultramodern::SchedulerTask audit;
};
struct ObservedRspTask {
    OSTask* task;
    ultramodern::SchedulerTask audit;
};
struct EventTarget {
    PTR(OSMesgQueue) queue;
    OSMesg message;
    std::uint64_t registration, queue_lifetime;
};
struct SteppedRspTask : ObservedRspTask { EventTarget sp; };
struct SteppedSpTaskAction : ObservedSpTaskAction { EventTarget sp, dp; bool hidden = false; };
using RspDispatch = std::variant<OSTask*, ObservedRspTask, SteppedRspTask>;

struct ScreenUpdateAction {
    ultramodern::renderer::ViRegs regs;
    bool canonical = false;
    bool hidden = false; // canonical only: frame-step hidden output, decided when the VI tick was produced
};

// Frame-step only: a producer that enqueued a canonical action on the non-blocking step queue also wakes the gfx thread,
// which would otherwise notice it at its next 1 ms poll. Carries no work; the order of the step queue is unchanged.
struct WakeAction {
};

struct UpdateConfigAction {
};

struct DummyWorkloadAction {
    int32_t fb_address;
};

using Action = std::variant<SpTaskAction, ObservedSpTaskAction, SteppedSpTaskAction, ScreenUpdateAction, UpdateConfigAction, DummyWorkloadAction, WakeAction>;

struct StepActions {
    moodycamel::ConcurrentQueue<Action> queue{64};
    // Both producers hold the guest baton, sharing one precreated stream.
    moodycamel::ProducerToken producer{queue};
};

struct ViState {
    const OSViMode* mode = nullptr;
    PTR(void) framebuffer;
    PTR(OSMesg) mq;
    OSMesg msg;
    uint32_t state;
    uint32_t control;
    int retrace_count = 1;
};

#define VI_STATE_BLACK 0x20
#define VI_STATE_REPEATLINE 0x40

static struct {
    struct {
        std::thread thread;
        int cur_state;
        int field;
        ViState states[2];
        ultramodern::renderer::ViRegs regs;
        ultramodern::renderer::ViRegs update_screen_regs;

        ViState* get_next_state() {
            return &states[cur_state ^ 1];
        }
        ViState* get_cur_state() {
            return &states[cur_state];
        }
        void update_vi() {
            ViState* next_state = get_next_state();
            const OSViMode* next_mode = next_state->mode;
            if (next_mode == nullptr) {
                // Skip the update if the next mode hasn't been set yet.
                return;
            }

            const OSViCommonRegs* common_regs = &next_mode->comRegs;
            const OSViFieldRegs* field_regs = &next_mode->fldRegs[field];
            PTR(void) framebuffer = osVirtualToPhysical(next_state->framebuffer);
            PTR(void) origin = framebuffer + field_regs->origin;

            // Process the VI state flags.
            uint32_t hStart = common_regs->hStart;
            if (next_state->state & VI_STATE_BLACK) {
                hStart = 0;
            }

            uint32_t yScale = field_regs->yScale;
            if (next_state->state & VI_STATE_REPEATLINE) {
                yScale = 0;
                origin = framebuffer;
            }

            // TODO implement osViFade

            // Update VI registers.
            regs.VI_ORIGIN_REG = origin;
            regs.VI_WIDTH_REG = common_regs->width;
            regs.VI_TIMING_REG = common_regs->burst;
            regs.VI_V_SYNC_REG = common_regs->vSync;
            regs.VI_H_SYNC_REG = common_regs->hSync;
            regs.VI_LEAP_REG = common_regs->leap;
            regs.VI_H_START_REG = hStart;
            regs.VI_V_START_REG = field_regs->vStart; // TODO implement osViExtendVStart
            regs.VI_V_BURST_REG = field_regs->vBurst;
            regs.VI_INTR_REG = field_regs->vIntr;
            regs.VI_X_SCALE_REG = common_regs->xScale; // TODO implement osViSetXScale
            regs.VI_Y_SCALE_REG = yScale; // TODO implement osViSetYScale
            regs.VI_STATUS_REG = next_state->control;
            
            // Swap VI states.
            cur_state ^= 1;
            *get_next_state() = *get_cur_state();
        }
    } vi;
    struct {
        std::thread gfx_thread;
        std::thread task_thread;
        PTR(OSMesgQueue) mq = NULLPTR;
        OSMesg msg = (OSMesg)0;
    } sp;
    struct {
        PTR(OSMesgQueue) mq = NULLPTR;
        OSMesg msg = (OSMesg)0;
    } dp;
    struct {
        PTR(OSMesgQueue) mq = NULLPTR;
        OSMesg msg = (OSMesg)0;
    } ai;
    struct {
        PTR(OSMesgQueue) mq = NULLPTR;
        OSMesg msg = (OSMesg)0;
    } si;
    // The same message queue may be used for multiple events, so share a mutex for all of them
    std::mutex message_mutex;
    uint8_t* rdram;
    moodycamel::BlockingConcurrentQueue<Action> action_queue{};
    moodycamel::BlockingConcurrentQueue<RspDispatch> sp_task_queue{};
    std::optional<StepActions> step_actions;
    moodycamel::ConcurrentQueue<OSThread*> deleted_threads{};
} events_context{};
static std::array<std::uint64_t, 16> event_registrations{};
static std::atomic<bool> presentation_queued{false};

ultramodern::renderer::ViRegs* ultramodern::renderer::get_vi_regs() {
    return &events_context.vi.update_screen_regs;
}

extern "C" void osSetEventMesg(RDRAM_ARG OSEvent event_id, PTR(OSMesgQueue) mq_, OSMesg msg) {
    std::lock_guard lock{ events_context.message_mutex };
    if (ultramodern::frame_step::enabled() && event_id >= 0 && event_id < event_registrations.size())
        ++event_registrations[event_id];

    switch (event_id) {
        case OS_EVENT_SP:
            events_context.sp.msg = msg;
            events_context.sp.mq = mq_;
            break;
        case OS_EVENT_DP:
            events_context.dp.msg = msg;
            events_context.dp.mq = mq_;
            break;
        case OS_EVENT_AI:
            events_context.ai.msg = msg;
            events_context.ai.mq = mq_;
            break;
        case OS_EVENT_SI:
            events_context.si.msg = msg;
            events_context.si.mq = mq_;
    }
}

extern "C" void osViSetEvent(RDRAM_ARG PTR(OSMesgQueue) mq_, OSMesg msg, u32 retrace_count) {
    std::lock_guard lock{ events_context.message_mutex };
    if (ultramodern::frame_step::enabled()) ++event_registrations[OS_EVENT_VI];
    ViState* next_state = events_context.vi.get_next_state();
    next_state->mq = mq_;
    next_state->msg = msg;
    next_state->retrace_count = retrace_count;
}

uint64_t total_vis = 0;
static int step_remaining_retraces = 1; // hoisted from advance_vi so the checkpoint domain can reach it

void ultramodern::frame_step::advance_vi() {
    std::lock_guard lock{events_context.message_mutex};
    ++total_vis;
    events_context.vi.update_vi();
    auto* state = events_context.vi.get_cur_state();
    if (--step_remaining_retraces == 0) {
        if (state->mq != NULLPTR)
            enqueue_registered(state->mq, state->msg, static_cast<int>(EventMessageSource::Vi),
                event_registrations[OS_EVENT_VI], frame_step::queue_generation(static_cast<std::uint32_t>(state->mq)));
        step_remaining_retraces = state->retrace_count;
    }
    if (events_context.ai.mq != NULLPTR)
        enqueue_registered(events_context.ai.mq, events_context.ai.msg, static_cast<int>(EventMessageSource::Ai),
            event_registrations[OS_EVENT_AI], frame_step::queue_generation(static_cast<std::uint32_t>(events_context.ai.mq)));
    frame_step::reader_started();
    if (!events_context.step_actions->queue.try_enqueue(events_context.step_actions->producer,
            ScreenUpdateAction{events_context.vi.regs, true, frame_step::hidden::active()}))
        fail("frame-step graphics action capacity exceeded");
    events_context.action_queue.enqueue(WakeAction{});
}

// Checkpoint domain (class R + A): guest-visible VI/event registration state. The step/sp queues must be empty (every
// native reader retired); the presentation action queue, RT64 state and update_screen_regs are class X.
static bool events_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string& refusal) {
    if (events_context.step_actions && events_context.step_actions->queue.size_approx() != 0) {
        refusal = "native readers/tasks pending (graphics action queue not empty)";
        return false;
    }
    if (events_context.sp_task_queue.size_approx() != 0) {
        refusal = "native readers/tasks pending (RSP task queue not empty)";
        return false;
    }
    std::lock_guard lock{events_context.message_mutex};
    ultramodern::checkpoint::BlobWriter writer(blob);
    writer.put(events_context.vi.cur_state);
    writer.put(events_context.vi.field);
    for (const auto& state : events_context.vi.states) {
        const std::int64_t mode = state.mode ? reinterpret_cast<const std::uint8_t*>(state.mode) - rdram : -1; // host pointer -> RDRAM offset
        writer.put(mode);
        writer.put(state.framebuffer);
        writer.put(state.mq);
        writer.put(state.msg);
        writer.put(state.state);
        writer.put(state.control);
        writer.put(state.retrace_count);
    }
    writer.put(events_context.vi.regs); // 14 unsigned words, no padding
    for (const auto* target : {&events_context.sp.mq, &events_context.dp.mq, &events_context.ai.mq, &events_context.si.mq}) writer.put(*target);
    for (const auto* target : {&events_context.sp.msg, &events_context.dp.msg, &events_context.ai.msg, &events_context.si.msg}) writer.put(*target);
    writer.put(event_registrations);
    writer.put(total_vis);
    writer.put(step_remaining_retraces);
    return true;
}
static void events_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    std::lock_guard lock{events_context.message_mutex};
    ultramodern::checkpoint::BlobReader reader(blob);
    reader.get(events_context.vi.cur_state);
    reader.get(events_context.vi.field);
    for (auto& state : events_context.vi.states) {
        std::int64_t mode = -1;
        reader.get(mode);
        state.mode = mode < 0 ? nullptr : reinterpret_cast<const OSViMode*>(rdram + mode);
        reader.get(state.framebuffer);
        reader.get(state.mq);
        reader.get(state.msg);
        reader.get(state.state);
        reader.get(state.control);
        reader.get(state.retrace_count);
    }
    reader.get(events_context.vi.regs);
    for (auto* target : {&events_context.sp.mq, &events_context.dp.mq, &events_context.ai.mq, &events_context.si.mq}) reader.get(*target);
    for (auto* target : {&events_context.sp.msg, &events_context.dp.msg, &events_context.ai.msg, &events_context.si.msg}) reader.get(*target);
    reader.get(event_registrations);
    reader.get(total_vis);
    reader.get(step_remaining_retraces);
}
void ultramodern::checkpoint::register_events_domain() { register_domain({"events", events_save, events_restore, nullptr}); }

extern std::atomic_bool exited;
extern moodycamel::LightweightSemaphore graphics_shutdown_ready;

void set_dummy_vi(bool odd);

void vi_thread_func() {
    ultramodern::set_message_producer_identity({ultramodern::MessageProducerRole::vi, 0, 1});
    ultramodern::set_native_thread_name("VI Thread");
    // This thread should be prioritized over every other thread in the application, as it's what allows
    // the game to generate new audio and gfx lists.
    ultramodern::set_native_thread_priority(ultramodern::ThreadPriority::Critical);
    using namespace std::chrono_literals;

    int remaining_retraces = 1;
    auto next_presentation = std::chrono::steady_clock::now();

    while (!exited) {
        if (ultramodern::frame_step::enabled()) {
            // Presentation/input sampling remains on host time. It cannot
            // change guest VI state or enqueue canonical VI/AI interrupts.
            next_presentation += 16667us;
            std::this_thread::sleep_until(next_presentation);
            if (next_presentation < std::chrono::steady_clock::now() - 1s)
                next_presentation = std::chrono::steady_clock::now();
            if (!presentation_queued.exchange(true, std::memory_order_acq_rel)) {
                if (!ultramodern::is_game_started()) {
                    static bool odd = false;
                    events_context.action_queue.enqueue(DummyWorkloadAction{static_cast<int32_t>(0x80700000u + (odd ? 0x25800u : 0u))});
                    odd = !odd;
                }
                std::lock_guard lock{events_context.message_mutex};
                events_context.action_queue.enqueue(ScreenUpdateAction{events_context.vi.regs});
            }
            if (events_callbacks.vi_callback) events_callbacks.vi_callback();
            continue;
        }
        // Determine the next VI time (more accurate than adding 16ms each VI interrupt)
        auto next = ultramodern::get_start() + (total_vis * 1000000us) / (60 * ultramodern::get_speed_multiplier());
        //if (next > std::chrono::high_resolution_clock::now()) {
        //    printf("Sleeping for %" PRIu64 " us to get from %" PRIu64 " us to %" PRIu64 " us \n",
        //        (next - std::chrono::high_resolution_clock::now()) / 1us,
        //        (std::chrono::high_resolution_clock::now() - events_context.start) / 1us,
        //        (next - events_context.start) / 1us);
        //} else {
        //    printf("No need to sleep\n");
        //}
        // Detect if there's more than a second to wait and wait a fixed amount instead for the next VI if so, as that usually means the system clock went back in time.
        if (std::chrono::floor<std::chrono::seconds>(next - std::chrono::high_resolution_clock::now()) > 1s) {
            // printf("Skipping the next VI wait\n");
            next = std::chrono::high_resolution_clock::now();
        }
        ultramodern::sleep_until(next);
        auto time_now = ultramodern::time_since_start();
        // Calculate how many VIs have passed
        uint64_t new_total_vis = (time_now * (60 * ultramodern::get_speed_multiplier()) / 1000ms) + 1;
        if (new_total_vis > total_vis + 1) {
            //printf("Skipped % " PRId64 " frames in VI interupt thread!\n", new_total_vis - total_vis - 1);
        }
        total_vis = new_total_vis;

        // If the game hasn't started yet, set a dummy VI mode and origin.
        if (!ultramodern::is_game_started()) {
            static bool odd = false;
            set_dummy_vi(odd);
            odd = !odd;

            events_context.action_queue.enqueue(DummyWorkloadAction{events_context.vi.get_next_state()->framebuffer});
        }

        // Queue a screen update for the graphics thread with the current VI register state.
        // Doing this before the VI update is equivalent to updating the screen after the previous frame's scanout finished.
        events_context.action_queue.enqueue(ScreenUpdateAction{ events_context.vi.regs });

        // Update VI registers and swap VI modes.
        events_context.vi.update_vi();

        // If the game has started, handle sending VI and AI events.
        if (ultramodern::is_game_started()) {
            remaining_retraces--;
            
            std::lock_guard lock{ events_context.message_mutex };
            ViState* cur_state = events_context.vi.get_cur_state();
            if (remaining_retraces == 0) {
                if (cur_state->mq != NULLPTR) {
                    // Send a message to the VI queue, and do not set it to be requeued if the queue was full.
                    // The worst case scenario is that the game misses a VI message and has to wait a little longer for the next. 
                    ultramodern::enqueue_external_message_src(cur_state->mq, cur_state->msg, false, ultramodern::EventMessageSource::Vi);
                }
                remaining_retraces = cur_state->retrace_count;
            }
            if (events_context.ai.mq != NULLPTR) {
                // Send a message to the VI queue, and do not set it to be requeued if the queue was full for the same reason as the VI message above.
                ultramodern::enqueue_external_message_src(events_context.ai.mq, events_context.ai.msg, false, ultramodern::EventMessageSource::Ai);
            }
        }

        if (events_callbacks.vi_callback != nullptr) {
            events_callbacks.vi_callback();
        }
    }
}

void sp_complete(const EventTarget* target = nullptr) {
    if (target) {
        ultramodern::frame_step::enqueue_registered(target->queue, target->message,
            static_cast<int>(ultramodern::EventMessageSource::Sp), target->registration, target->queue_lifetime);
        return;
    }
    uint8_t* rdram = events_context.rdram;
    std::lock_guard lock{ events_context.message_mutex };
    ultramodern::enqueue_external_message_src(events_context.sp.mq, events_context.sp.msg, false, ultramodern::EventMessageSource::Sp);
}

void dp_complete(const EventTarget* target = nullptr) {
    if (target) {
        ultramodern::frame_step::enqueue_registered(target->queue, target->message,
            static_cast<int>(ultramodern::EventMessageSource::Dp), target->registration, target->queue_lifetime);
        return;
    }
    uint8_t* rdram = events_context.rdram;
    std::lock_guard lock{ events_context.message_mutex };
    ultramodern::enqueue_external_message_src(events_context.dp.mq, events_context.dp.msg, false, ultramodern::EventMessageSource::Dp);
}

void task_thread_func(uint8_t* rdram, moodycamel::LightweightSemaphore* thread_ready) {
    ultramodern::set_message_producer_identity({ultramodern::MessageProducerRole::sp_task, 0, 1});
    ultramodern::set_native_thread_name("SP Task Thread");
    ultramodern::set_native_thread_priority(ultramodern::ThreadPriority::Normal);

    // Notify the caller thread that this thread is ready.
    thread_ready->signal();

    try {
    while (true) {
        // Wait until an RSP task has been sent
        RspDispatch dispatch;
        events_context.sp_task_queue.wait_dequeue(dispatch);
        auto* observed = std::get_if<ObservedRspTask>(&dispatch);
        auto* stepped = std::get_if<SteppedRspTask>(&dispatch);
        if (stepped) observed = stepped;
        OSTask* task = observed ? observed->task : std::get<OSTask*>(dispatch);

        if (task == nullptr) {
            return;
        }
        if (observed && (ultramodern::scheduler_observer_enabled() || stepped)) {
            ultramodern::scheduler_set_task(observed->audit);
            ultramodern::emit_scheduler_event({ultramodern::SchedulerEventKind::task_begin});
        }

        if (!ultramodern::rsp::run_task(PASS_RDRAM task)) {
            if (ultramodern::frame_step::enabled()) ultramodern::frame_step::fail("native RSP task execution failed");
            fprintf(stderr, "Failed to execute task type: %" PRIu32 "\n", task->t.type);
            ULTRAMODERN_QUICK_EXIT();
        }

        // Tell the game that the RSP has completed
        sp_complete(stepped ? &stepped->sp : nullptr);
        if (observed && (ultramodern::scheduler_observer_enabled() || stepped)) {
            ultramodern::emit_scheduler_event({ultramodern::SchedulerEventKind::task_end});
            ultramodern::scheduler_set_task({});
        }
        if (stepped) ultramodern::frame_step::task_retired();
    }
    } catch (const ultramodern::frame_step::Failure&) {
        // fail() has published the fatal reason and requested normal shutdown.
    }
}

std::atomic_uint32_t display_refresh_rate = 60;
std::atomic<float> resolution_scale = 1.0f;

uint32_t ultramodern::get_target_framerate(uint32_t original) {
    auto& config = ultramodern::renderer::get_graphics_config();

    switch (config.rr_option) {
        case ultramodern::renderer::RefreshRate::Original:
        default:
            return original;
        case ultramodern::renderer::RefreshRate::Manual:
            return config.rr_manual_value;
        case ultramodern::renderer::RefreshRate::Display:
            return display_refresh_rate.load();
    }
}

uint32_t ultramodern::get_display_refresh_rate() {
    return display_refresh_rate.load();
}

float ultramodern::get_resolution_scale() {
    return resolution_scale.load();
}

void ultramodern::trigger_config_action() {
    events_context.action_queue.enqueue(UpdateConfigAction{});
}

std::atomic<ultramodern::renderer::SetupResult> renderer_setup_result = ultramodern::renderer::SetupResult::Success;
std::atomic<ultramodern::renderer::GraphicsApi> renderer_chosen_api = ultramodern::renderer::GraphicsApi::Auto;

// Frame-step: report how much the renderer has written into guest RAM so far (a tripwire when render-to-RAM is off).
static void publish_renderer_writes(const ultramodern::renderer::RendererContext& context) {
    if (!ultramodern::frame_step::enabled()) return;
    std::uint64_t calls = 0, bytes = 0;
    context.guest_memory_writes(calls, bytes);
    ultramodern::frame_step::hidden::renderer_writes(calls, bytes);
}

void gfx_thread_func(uint8_t* rdram, moodycamel::LightweightSemaphore* thread_ready, ultramodern::renderer::WindowHandle window_handle) {
    ultramodern::set_message_producer_identity({ultramodern::MessageProducerRole::gfx, 0, 1});
    bool enabled_instant_present = false;
    using namespace std::chrono_literals;

    ultramodern::set_native_thread_name("Gfx Thread");
    ultramodern::set_native_thread_priority(ultramodern::ThreadPriority::Normal);

    auto old_config = ultramodern::renderer::get_graphics_config();

    auto renderer_context = ultramodern::renderer::create_render_context(rdram, window_handle, ultramodern::renderer::get_graphics_config().developer_mode);

    renderer_chosen_api.store(renderer_context->get_chosen_api());
    if (!renderer_context->valid()) {
        renderer_setup_result.store(renderer_context->get_setup_result());
        // Notify the caller thread that this thread is ready.
        thread_ready->signal();
        return;
    }

    if (events_callbacks.gfx_init_callback != nullptr) {
        events_callbacks.gfx_init_callback();
    }

    ultramodern::rsp::init();

    // Notify the caller thread that this thread is ready.
    thread_ready->signal();

    try {
    while (!exited) {
        // Try to pull an action from the queue
        Action action;
        bool have_action = ultramodern::frame_step::enabled() && events_context.step_actions->queue.try_dequeue(action);
        if (have_action || events_context.action_queue.wait_dequeue_timed(action, 1ms)) {
            // Determine the action type and act on it
            const auto* observed_task = std::get_if<ObservedSpTaskAction>(&action);
            const auto* stepped_task = std::get_if<SteppedSpTaskAction>(&action);
            if (stepped_task) observed_task = stepped_task;
            const auto* task_action = observed_task ? static_cast<const SpTaskAction*>(observed_task) : std::get_if<SpTaskAction>(&action);
            if (task_action) {
                if (observed_task && (ultramodern::scheduler_observer_enabled() || stepped_task)) {
                    ultramodern::scheduler_set_task(observed_task->audit);
                    ultramodern::emit_scheduler_event({ultramodern::SchedulerEventKind::task_begin});
                }
                // Tell the game that the RSP completed instantly. This will allow it to queue other task types, but it won't
                // start another graphics task until the RDP is also complete. Games usually preserve the RSP inputs until the RDP
                // is finished as well, so sending this early shouldn't be an issue in most cases.
                // If this causes issues then the logic can be replaced with responding to yield requests.
                if (!stepped_task) sp_complete();
                ultramodern::measure_input_latency();

                PTR(u64) displaylist = task_action->task.t.data_ptr;
                ultramodern::extensions::on_displaylist_submitted(displaylist);

                [[maybe_unused]] auto renderer_start = std::chrono::high_resolution_clock::now();
                // Frame-step hidden output: the list is not drawn, but every completion below still happens in order. A
                // renderer that can write guest memory never skips (fail closed; counted as rendered anyway).
                const bool hidden_task = stepped_task && stepped_task->hidden;
                const bool skip_render = hidden_task && ultramodern::frame_step::hidden::skip_display_list(renderer_context->writes_guest_memory());
                if (!skip_render) {
                    const auto timing_start = ultramodern::frame_step::timing::now(); // 0 unless SK2_CHECKPOINT_TIMING
                    const auto draw_start = std::chrono::steady_clock::now();
                    renderer_context->send_dl(&task_action->task);
                    // Always: the longest display list, for the session log (the guest waits for this call).
                    ultramodern::frame_step::renderer_time::note_display_list(static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - draw_start).count()));
                    if (timing_start && stepped_task) ultramodern::frame_step::timing::render(ultramodern::frame_step::timing::now() - timing_start, hidden_task);
                    publish_renderer_writes(*renderer_context);
                }
                [[maybe_unused]] auto renderer_end = std::chrono::high_resolution_clock::now();
                // In step mode neither completion can let a guest reuse the
                // display list while send_dl is still reading it.
                if (stepped_task) sp_complete(&stepped_task->sp);

                dp_complete(stepped_task ? &stepped_task->dp : nullptr);
                // TODO hook the parsed event up to the actual parsing point when a callback is added to RT64.
                ultramodern::extensions::on_displaylist_parsed(displaylist);
                ultramodern::extensions::on_displaylist_completed(displaylist);
                if (observed_task && (ultramodern::scheduler_observer_enabled() || stepped_task)) {
                    ultramodern::emit_scheduler_event({ultramodern::SchedulerEventKind::task_end});
                    ultramodern::scheduler_set_task({});
                }
                if (stepped_task) ultramodern::frame_step::task_retired();
                // printf("Renderer ProcessDList time: %d us\n", static_cast<u32>(std::chrono::duration_cast<std::chrono::microseconds>(renderer_end - renderer_start).count()));
            }
            else if (const auto* screen_update_action = std::get_if<ScreenUpdateAction>(&action)) {
                if (ultramodern::frame_step::enabled() && !screen_update_action->canonical)
                    presentation_queued.store(false, std::memory_order_release);
                bool presentation_reader = false;
                if (ultramodern::frame_step::enabled() && !screen_update_action->canonical) {
                    presentation_reader = ultramodern::frame_step::begin_presentation();
                    if (!presentation_reader) continue;
                }
                const auto present_start = std::chrono::steady_clock::now();
                bool presented = true;
                if (presentation_reader) renderer_context->redraw_cached();
                else if (screen_update_action->canonical && screen_update_action->hidden) {
                    // Hidden output: the VI registers stay current for the next shown update, nothing is presented.
                    events_context.vi.update_screen_regs = screen_update_action->regs;
                    ultramodern::frame_step::hidden::screen_update_skipped();
                    presented = false;
                } else {
                    events_context.vi.update_screen_regs = screen_update_action->regs;
                    const auto timing_start = ultramodern::frame_step::timing::now();
                    renderer_context->update_screen();
                    if (timing_start && screen_update_action->canonical)
                        ultramodern::frame_step::timing::render(ultramodern::frame_step::timing::now() - timing_start);
                    publish_renderer_writes(*renderer_context);
                }
                // Always: the longest presentation, for the session log (the next display list waits behind this call).
                if (presented) ultramodern::frame_step::renderer_time::note_present(static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - present_start).count()));
                display_refresh_rate = renderer_context->get_display_framerate();
                resolution_scale = renderer_context->get_resolution_scale();
                if (screen_update_action->canonical) ultramodern::frame_step::task_retired();
                if (presentation_reader) ultramodern::frame_step::end_presentation();
            }
            else if (const auto* config_action = std::get_if<UpdateConfigAction>(&action)) {
                (void)config_action;
                auto new_config = ultramodern::renderer::get_graphics_config();
                if (renderer_context->update_config(old_config, new_config)) {
                    old_config = new_config;
                }
            }
            else if (const auto* dummy_workload_action = std::get_if<DummyWorkloadAction>(&action)) {
                if (!ultramodern::frame_step::enabled()) renderer_context->send_dummy_workload(dummy_workload_action->fb_address);
                else if (!ultramodern::is_game_started() && ultramodern::frame_step::begin_presentation()) {
                    renderer_context->send_dummy_workload(dummy_workload_action->fb_address);
                    publish_renderer_writes(*renderer_context);
                    ultramodern::frame_step::end_presentation();
                }
            }
        }
    }
    } catch (const ultramodern::frame_step::Failure&) {
        // Retire the renderer through its normal shutdown path below.
    }

    graphics_shutdown_ready.wait();
    renderer_context->shutdown();
}

#define VI_CTRL_TYPE_16             0x00002
#define VI_CTRL_TYPE_32             0x00003
#define VI_CTRL_GAMMA_DITHER_ON     0x00004
#define VI_CTRL_GAMMA_ON            0x00008
#define VI_CTRL_DIVOT_ON            0x00010
#define VI_CTRL_SERRATE_ON          0x00040
#define VI_CTRL_ANTIALIAS_MASK      0x00300
#define VI_CTRL_ANTIALIAS_MODE_1    0x00100
#define VI_CTRL_ANTIALIAS_MODE_2    0x00200
#define VI_CTRL_ANTIALIAS_MODE_3    0x00300
#define VI_CTRL_PIXEL_ADV_MASK      0x01000
#define VI_CTRL_PIXEL_ADV_1         0x01000
#define VI_CTRL_PIXEL_ADV_2         0x02000
#define VI_CTRL_PIXEL_ADV_3         0x03000
#define VI_CTRL_DITHER_FILTER_ON    0x10000

static const OSViMode dummy_mode = []() {
    OSViMode ret{};

    ret.type = 2;
    ret.comRegs.ctrl = VI_CTRL_TYPE_16 | VI_CTRL_GAMMA_DITHER_ON | VI_CTRL_GAMMA_ON | VI_CTRL_DIVOT_ON | VI_CTRL_ANTIALIAS_MODE_1 | VI_CTRL_PIXEL_ADV_3;
    ret.comRegs.width = 0x140;
    ret.comRegs.burst = 0x03E52239;
    ret.comRegs.vSync = 0x20D;
    ret.comRegs.hSync = 0xC15;
    ret.comRegs.leap = 0x0C150C15;
    ret.comRegs.hStart = 0x006C02EC;
    ret.comRegs.xScale = 0x200;
    ret.comRegs.vCurrent = 0x0;

    for (int field = 0; field < 2; field++) {
        ret.fldRegs[field].origin = 0x280;
        ret.fldRegs[field].yScale = 0x400;
        ret.fldRegs[field].vStart = 0x2501FF;
        ret.fldRegs[field].vBurst = 0xE0204;
        ret.fldRegs[field].vIntr = 0x2;
    }

    return ret;
}();

void set_dummy_vi(bool odd) {
    ViState* next_state = events_context.vi.get_next_state();
    next_state->mode = &dummy_mode;
    next_state->control = next_state->mode->comRegs.ctrl;
    // Set up a dummy framebuffer.
    next_state->framebuffer = 0x80700000;
    if (odd) {
        next_state->framebuffer += 0x25800;
    }
}

extern "C" void osViSwapBuffer(RDRAM_ARG PTR(void) frameBufPtr) {
    std::lock_guard lock{ events_context.message_mutex };
    events_context.vi.get_next_state()->framebuffer = frameBufPtr;
}

extern "C" void osViSetMode(RDRAM_ARG PTR(OSViMode) mode_) {
    std::lock_guard lock{ events_context.message_mutex };
    OSViMode* mode = TO_PTR(OSViMode, mode_);
    ViState* next_state = events_context.vi.get_next_state();
    next_state->mode = mode;
    next_state->control = next_state->mode->comRegs.ctrl;
}

#define OS_VI_GAMMA_ON          0x0001
#define OS_VI_GAMMA_OFF         0x0002
#define OS_VI_GAMMA_DITHER_ON   0x0004
#define OS_VI_GAMMA_DITHER_OFF  0x0008
#define OS_VI_DIVOT_ON          0x0010
#define OS_VI_DIVOT_OFF         0x0020
#define OS_VI_DITHER_FILTER_ON  0x0040
#define OS_VI_DITHER_FILTER_OFF 0x0080

extern "C" void osViSetSpecialFeatures(uint32_t func) {
    std::lock_guard lock{ events_context.message_mutex };
    ViState* next_state = events_context.vi.get_next_state();
    uint32_t* control_out = &next_state->control;
    if ((func & OS_VI_GAMMA_ON) != 0) {
        *control_out |= VI_CTRL_GAMMA_ON;
    }

    if ((func & OS_VI_GAMMA_OFF) != 0) {
        *control_out &= ~VI_CTRL_GAMMA_ON;
    }

    if ((func & OS_VI_GAMMA_DITHER_ON) != 0) {
        *control_out |= VI_CTRL_GAMMA_DITHER_ON;
    }

    if ((func & OS_VI_GAMMA_DITHER_OFF) != 0) {
        *control_out &= ~VI_CTRL_GAMMA_DITHER_ON;
    }

    if ((func & OS_VI_DIVOT_ON) != 0) {
        *control_out |= VI_CTRL_DIVOT_ON;
    }

    if ((func & OS_VI_DIVOT_OFF) != 0) {
        *control_out &= ~VI_CTRL_DIVOT_ON;
    }

    if ((func & OS_VI_DITHER_FILTER_ON) != 0) {
        *control_out |= VI_CTRL_DITHER_FILTER_ON;
        *control_out &= ~VI_CTRL_ANTIALIAS_MASK;
    }

    if ((func & OS_VI_DITHER_FILTER_OFF) != 0) {
        *control_out &= ~VI_CTRL_DITHER_FILTER_ON;
        *control_out |= next_state->mode->comRegs.ctrl & VI_CTRL_ANTIALIAS_MASK;
    }
}

extern "C" void osViBlack(uint8_t active) {
    std::lock_guard lock{ events_context.message_mutex };
    ViState* next_state = events_context.vi.get_next_state();
    uint32_t* state_out = &next_state->state;
    if (active) {
        *state_out |= VI_STATE_BLACK;
    } else {
        *state_out &= ~VI_STATE_BLACK;
    }
}

extern "C" void osViRepeatLine(uint8_t active) {
    std::lock_guard lock{ events_context.message_mutex };
    ViState* next_state = events_context.vi.get_next_state();
    uint32_t* state_out = &next_state->state;
    if (active) {
        *state_out |= VI_STATE_REPEATLINE;
    } else {
        *state_out &= ~VI_STATE_REPEATLINE;
    }
}

extern "C" void osViSetXScale(float scale) {
    if (scale != 1.0f) {
        assert(false);
    }
}

extern "C" void osViSetYScale(float scale) {
    if (scale != 1.0f) {
        assert(false);
    }
}

extern "C" PTR(void) osViGetNextFramebuffer() {
    return events_context.vi.get_next_state()->framebuffer;
}

extern "C" PTR(void) osViGetCurrentFramebuffer() {
    return events_context.vi.get_cur_state()->framebuffer;
}

void ultramodern::submit_rsp_task(RDRAM_ARG PTR(OSTask) task_) {
    OSTask* task = TO_PTR(OSTask, task_);
    if (frame_step::enabled()) {
        std::lock_guard lock{events_context.message_mutex};
        const EventTarget sp{events_context.sp.mq, events_context.sp.msg, event_registrations[OS_EVENT_SP],
            frame_step::queue_generation(static_cast<std::uint32_t>(events_context.sp.mq))};
        const EventTarget dp{events_context.dp.mq, events_context.dp.msg, event_registrations[OS_EVENT_DP],
            frame_step::queue_generation(static_cast<std::uint32_t>(events_context.dp.mq))};
        const SchedulerTask audit{frame_step::task_submitted(), static_cast<std::uint32_t>(task_),
            task->t.type, static_cast<std::uint32_t>(task->t.data_ptr)};
        SchedulerEvent event{SchedulerEventKind::task_submit};
        event.task = audit;
        emit_scheduler_event(event);
        if (task->t.type == M_GFXTASK) {
            if (!events_context.step_actions->queue.try_enqueue(events_context.step_actions->producer,
                    SteppedSpTaskAction{{{*task}, audit}, sp, dp, frame_step::hidden::active()}))
                frame_step::fail("frame-step graphics task capacity exceeded");
            events_context.action_queue.enqueue(WakeAction{});
        } else {
            if (!events_context.sp_task_queue.try_enqueue(SteppedRspTask{{task, audit}, sp}))
                frame_step::fail("frame-step RSP task capacity exceeded");
        }
        return;
    }
    if (scheduler_observer_enabled()) {
        static std::atomic<std::uint64_t> next_task{0};
        const SchedulerTask audit{next_task.fetch_add(1, std::memory_order_relaxed) + 1,
            static_cast<std::uint32_t>(task_), task->t.type, static_cast<std::uint32_t>(task->t.data_ptr)};
        SchedulerEvent event{SchedulerEventKind::task_submit};
        event.task = audit;
        emit_scheduler_event(event);
        if (task->t.type == M_GFXTASK) events_context.action_queue.enqueue(ObservedSpTaskAction{{*task}, audit});
        else events_context.sp_task_queue.enqueue(ObservedRspTask{task, audit});
        return;
    }

    // Send gfx tasks to the graphics action queue
    if (task->t.type == M_GFXTASK) {
        events_context.action_queue.enqueue(SpTaskAction{ *task });
    }
    // Set all other tasks as the RSP task
    else {
        events_context.sp_task_queue.enqueue(task);
    }
}

void ultramodern::send_si_message() {
    if (frame_step::enabled()) {
        std::lock_guard lock{events_context.message_mutex};
        frame_step::enqueue_registered(events_context.si.mq, events_context.si.msg,
            static_cast<int>(EventMessageSource::Si), event_registrations[OS_EVENT_SI],
            frame_step::queue_generation(static_cast<std::uint32_t>(events_context.si.mq)));
        return;
    }
    ultramodern::enqueue_external_message_src(events_context.si.mq, events_context.si.msg, false, ultramodern::EventMessageSource::Si);
}

void ultramodern::init_events(RDRAM_ARG ultramodern::renderer::WindowHandle window_handle) {
    if (frame_step::enabled()) {
        events_context.step_actions.emplace();
        if (!events_context.step_actions->producer.valid()) throw std::bad_alloc{};
        frame_step::set_callbacks(frame_step::advance_vi, frame_step::advance_timers);
        set_dummy_vi(false);
        events_context.vi.update_vi();
    }
    moodycamel::LightweightSemaphore gfx_thread_ready;
    moodycamel::LightweightSemaphore task_thread_ready;
    events_context.rdram = rdram;
    events_context.sp.gfx_thread = std::thread{ gfx_thread_func, rdram, &gfx_thread_ready, window_handle };
    events_context.sp.task_thread = std::thread{ task_thread_func, rdram, &task_thread_ready };

    // Wait for the two sp threads to be ready before continuing to prevent the game from
    // running before we're able to handle RSP tasks.
    gfx_thread_ready.wait();
    task_thread_ready.wait();

    ultramodern::renderer::SetupResult setup_result = renderer_setup_result.load();
    if (setup_result != ultramodern::renderer::SetupResult::Success) {
        auto show_renderer_error = [](const std::string& msg) {
            std::string error_msg = "An error has been encountered on startup: " + msg;

            ultramodern::error_handling::message_box(error_msg.c_str());
        };

        const std::string driver_os_suffix = "\nPlease make sure your GPU drivers and your OS are up to date.";
        switch (setup_result) {
            case ultramodern::renderer::SetupResult::Success:
                break;
            case ultramodern::renderer::SetupResult::DynamicLibrariesNotFound:
                show_renderer_error("Failed to load dynamic libraries. Make sure the DLLs are next to the recomp executable.");
                break;
            case ultramodern::renderer::SetupResult::InvalidGraphicsAPI:
                show_renderer_error(ultramodern::renderer::get_graphics_api_name(renderer_chosen_api.load()) + " is not supported on this platform. Please select a different graphics API.");
                break;
            case ultramodern::renderer::SetupResult::GraphicsAPINotFound:
                show_renderer_error("Unable to initialize " + ultramodern::renderer::get_graphics_api_name(renderer_chosen_api.load()) + "." + driver_os_suffix);
                break;
            case ultramodern::renderer::SetupResult::GraphicsDeviceNotFound:
                show_renderer_error("Unable to find compatible graphics device." + driver_os_suffix);
                break;
        }
        throw std::runtime_error("Failed to initialize the renderer");
    }

    events_context.vi.thread = std::thread{ vi_thread_func };
}

void ultramodern::join_event_threads() {
    events_context.sp.gfx_thread.join();
    events_context.vi.thread.join();

    // Send a null RSP task to indicate that the RSP task thread should exit.
    events_context.sp_task_queue.enqueue(static_cast<OSTask*>(nullptr));
    events_context.sp.task_thread.join();
}
