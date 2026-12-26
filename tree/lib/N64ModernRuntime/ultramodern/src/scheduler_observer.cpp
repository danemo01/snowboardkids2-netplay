#include "ultramodern/scheduler_observer.hpp"

#include <atomic>
#include <chrono>
#include <thread>

namespace {
ultramodern::SchedulerObserver observer = nullptr;
void* observer_context = nullptr;
std::atomic<bool> active{false};
std::atomic<std::uint64_t> in_flight{0};
std::atomic<std::uint64_t> input_anchor{0}, baton_epoch{0}, drain_epoch{0};
std::chrono::steady_clock::time_point start;
thread_local ultramodern::MessageProducerIdentity identity{};
thread_local ultramodern::SchedulerExecution execution{};
thread_local ultramodern::SchedulerTask task{};
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
}

void ultramodern::set_scheduler_observer(SchedulerObserver callback, void* context) noexcept {
    active.store(false, std::memory_order_seq_cst);
    while (in_flight.load(std::memory_order_seq_cst) != 0) std::this_thread::yield();
    observer = callback;
    observer_context = context;
    if (callback) {
        input_anchor.store(0, std::memory_order_relaxed);
        baton_epoch.store(0, std::memory_order_relaxed);
        drain_epoch.store(0, std::memory_order_relaxed);
        start = std::chrono::steady_clock::now();
        active.store(true, std::memory_order_seq_cst);
    }
}
bool ultramodern::scheduler_observer_enabled() noexcept { return active.load(std::memory_order_seq_cst); }
void ultramodern::close_scheduler_window() noexcept { active.store(false, std::memory_order_seq_cst); }
void ultramodern::scheduler_set_identity(MessageProducerIdentity value) noexcept {
    identity = value;
    execution = {};
    task = {};
}
ultramodern::SchedulerExecution ultramodern::scheduler_execution() noexcept { return execution; }
void ultramodern::scheduler_set_execution(SchedulerExecution value) noexcept { execution = value; }
void ultramodern::scheduler_set_task(SchedulerTask value) noexcept { task = value; }
ultramodern::SchedulerTask ultramodern::scheduler_task() noexcept { return task; }
void ultramodern::scheduler_set_drain(std::uint64_t value) noexcept { drain_epoch.store(value, std::memory_order_release); }
void ultramodern::scheduler_input_anchor(std::uint64_t frame, bool after) noexcept {
    input_anchor.store(((frame + 1) << 2) | (after ? 2 : 1), std::memory_order_release);
}
void ultramodern::emit_scheduler_event(SchedulerEvent event) noexcept {
    if (!scheduler_observer_enabled()) return;
    in_flight.fetch_add(1, std::memory_order_seq_cst);
    // The control thread may have closed admission between the fast check and
    // registration. Never touch callback/context/start without this recheck.
    if (!active.load(std::memory_order_seq_cst)) {
        in_flight.fetch_sub(1, std::memory_order_seq_cst);
        return;
    }
    event.monotonic_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count());
    const auto anchor = input_anchor.load(std::memory_order_acquire);
    event.input_started = anchor != 0;
    event.phase = anchor & 3;
    event.frame = anchor ? (anchor >> 2) - 1 : 0;
    event.baton_epoch = baton_epoch.load(std::memory_order_acquire);
    event.drain_epoch = drain_epoch.load(std::memory_order_acquire);
    event.executing = identity;
    event.execution = execution;
    if (!event.task.id && event.origin.task_id)
        event.task = {event.origin.task_id, event.origin.task_address, event.origin.task_type, event.origin.task_data};
    if (!event.task.id) event.task = task;
    observer(observer_context, event);
    in_flight.fetch_sub(1, std::memory_order_seq_cst);
}
void ultramodern::scheduler_baton(MessageProducerIdentity target) noexcept {
    if (!scheduler_observer_enabled()) return;
    baton_epoch.fetch_add(1, std::memory_order_release);
    SchedulerEvent event{SchedulerEventKind::baton};
    event.peer = target;
    emit_scheduler_event(event);
}
