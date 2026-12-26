#pragma once

#include "ultramodern/message_observer.hpp"

namespace ultramodern {
enum class SchedulerEventKind : std::uint8_t {
    enqueue_begin, enqueue_end, drain_begin, drain_end, queue_send, queue_send_fail,
    queue_receive, queue_receive_fail, block_send, block_recv, runnable, baton,
    task_submit, task_begin, task_end, input_prepare, input_end
};
enum class SchedulerApi : std::uint8_t { none, send, jam, recv };
struct SchedulerTask {
    std::uint64_t id = 0;
    std::uint32_t address = 0, type = 0, data = 0;
};
struct SchedulerExecution {
    SchedulerApi api = SchedulerApi::none;
    std::uint32_t requested_queue = 0, callsite_pc = 0;
    std::uint64_t os_call = 0;
};
struct SchedulerEvent {
    SchedulerEventKind kind{};
    std::uint64_t monotonic_ns = 0, frame = 0, baton_epoch = 0, drain_epoch = 0;
    std::uint8_t phase = 0;
    bool input_started = false;
    MessageProducerIdentity executing{}, peer{};
    SchedulerExecution execution{};
    MessageOrigin origin{};
    std::uint32_t queue = 0, message = 0;
    std::uint64_t queue_generation = 0, count = 0;
    bool jam = false, requeue = false;
    std::int32_t occupancy_before = -1, occupancy_after = -1, capacity = -1;
    SchedulerTask task{};
};
using SchedulerObserver = void (*)(void*, const SchedulerEvent&) noexcept;
// Install before thread creation. Control-thread replacement/clear closes
// admission and waits for admitted callbacks; guest window closure never waits.
// Callbacks may be concurrent and must not read RDRAM or the audit clock.
void set_scheduler_observer(SchedulerObserver observer, void* context) noexcept;
bool scheduler_observer_enabled() noexcept;
void close_scheduler_window() noexcept;
void emit_scheduler_event(SchedulerEvent event) noexcept;
void scheduler_set_identity(MessageProducerIdentity identity) noexcept;
SchedulerExecution scheduler_execution() noexcept;
void scheduler_set_execution(SchedulerExecution execution) noexcept;
void scheduler_set_task(SchedulerTask task) noexcept;
SchedulerTask scheduler_task() noexcept;
void scheduler_set_drain(std::uint64_t drain) noexcept;
void scheduler_baton(MessageProducerIdentity target) noexcept;
// One encoded atomic snapshot: 0=boot, otherwise ((frame+1)<<2)|phase.
// phase: 1=pre_input, 2=post_input. frame <= (UINT64_MAX>>2)-1.
void scheduler_input_anchor(std::uint64_t frame, bool after) noexcept;
class SchedulerCallsite {
    bool observing;
    SchedulerExecution previous{};
public:
    explicit SchedulerCallsite(std::uint32_t return_address) noexcept : observing(scheduler_observer_enabled()) {
        if (observing) {
            previous = scheduler_execution();
            auto execution = previous;
            execution.callsite_pc = return_address;
            scheduler_set_execution(execution);
        }
    }
    ~SchedulerCallsite() { if (observing) scheduler_set_execution(previous); }
};
} // namespace ultramodern
