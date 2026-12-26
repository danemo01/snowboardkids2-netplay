#include <thread>
#include <variant>
#include <set>
#include "blockingconcurrentqueue.h"

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/checkpoint.hpp"
#include <array>
#include <algorithm>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include "Windows.h"
#endif

// Start time for the program
static std::chrono::high_resolution_clock::time_point start_time = std::chrono::high_resolution_clock::now();
// Offset of the duration since program start used to calculate the value for osGetTime. 
static int64_t ostime_offset = 0;
// Game speed multiplier (1 means no speedup)
constexpr uint32_t speed_multiplier = 1;
// N64 CPU counter ticks per millisecond
constexpr uint32_t counter_per_ms = 46'875 * speed_multiplier;

struct OSTimer {
    PTR(OSTimer) unused1;
    PTR(OSTimer) unused2;
    OSTime interval;
    OSTime timestamp;
    PTR(OSMesgQueue) mq;
    OSMesg msg;
};

struct AddTimerAction {
    PTR(OSTimer) timer;
};

struct RemoveTimerAction {
    PTR(OSTimer) timer;
};

struct StopTimerAction {};
using Action = std::variant<AddTimerAction, RemoveTimerAction, StopTimerAction>;

struct {
    std::thread thread;
    moodycamel::BlockingConcurrentQueue<Action> action_queue{};
} timer_context;

// Step mode owns timers on the serialized guest/idle baton, not the native
// wall-clock thread. Timer addresses are stable tie-breakers for equal deadlines.
static std::array<PTR(OSTimer), 256> logical_timers{};
static std::size_t logical_timer_count = 0;

// Checkpoint domain (class R): the canonical logical timer set. SK2 never arms a timer, so it is normally empty.
static bool timer_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) {
    ultramodern::checkpoint::BlobWriter writer(blob);
    writer.put(static_cast<std::uint64_t>(logical_timer_count));
    writer.put_bytes(logical_timers.data(), logical_timers.size() * sizeof(PTR(OSTimer)));
    return true;
}
static void timer_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    ultramodern::checkpoint::BlobReader reader(blob);
    std::uint64_t count = 0;
    std::array<PTR(OSTimer), 256> timers{};
    if (reader.get(count) && reader.get_bytes(timers.data(), sizeof timers) && count <= timers.size()) {
        logical_timers = timers;
        logical_timer_count = static_cast<std::size_t>(count);
    }
}
void ultramodern::checkpoint::register_timer_domain() { register_domain({"timers", timer_save, timer_restore, nullptr}); }

void ultramodern::frame_step::advance_timers(RDRAM_ARG std::uint64_t now) {
    for (std::size_t deliveries = 0;; ++deliveries) {
        PTR(OSTimer) earliest = NULLPTR;
        for (std::size_t index = 0; index < logical_timer_count; ++index) {
            const auto address = logical_timers[index];
            const auto* timer = TO_PTR(OSTimer, address);
            if (timer->timestamp <= now && (!earliest ||
                timer->timestamp < TO_PTR(OSTimer, earliest)->timestamp ||
                (timer->timestamp == TO_PTR(OSTimer, earliest)->timestamp && static_cast<u32>(address) < static_cast<u32>(earliest))))
                earliest = address;
        }
        if (!earliest) return;
        if (deliveries == 4096) fail("frame-step timer ingress capacity exceeded");
        auto* timer = TO_PTR(OSTimer, earliest);
        enqueue_external_message_src(timer->mq, timer->msg, false, EventMessageSource::Timer);
        if (timer->interval) timer->timestamp += timer->interval;
        else {
            auto slot = std::find(logical_timers.begin(), logical_timers.begin() + logical_timer_count, earliest);
            *slot = logical_timers[--logical_timer_count];
        }
    }
}

uint64_t duration_to_ticks(std::chrono::high_resolution_clock::duration duration) {
    uint64_t delta_micros = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    // More accurate than using a floating point timer, will only overflow after running for 12.47 years
    // Units: (micros * (counts/millis)) / (micros/millis) = counts
    uint64_t total_count = (delta_micros * counter_per_ms) / 1000;

    return total_count;
}

std::chrono::microseconds ticks_to_duration(uint64_t ticks) {
    using namespace std::chrono_literals;
    return ticks * 1000us / counter_per_ms;
}

std::chrono::high_resolution_clock::time_point ticks_to_timepoint(uint64_t ticks) {
    return start_time + ticks_to_duration(ticks);
}

uint64_t time_now() {
    if (ultramodern::frame_step::enabled()) return ultramodern::frame_step::ticks();
    return duration_to_ticks(std::chrono::high_resolution_clock::now() - start_time);
}

void timer_thread(RDRAM_ARG1) {
    ultramodern::set_message_producer_identity({ultramodern::MessageProducerRole::timer, 0, 1});
    ultramodern::set_native_thread_name("Timer Thread");
    ultramodern::set_native_thread_priority(ultramodern::ThreadPriority::VeryHigh);

    // Lambda comparator function to keep the set ordered
    auto timer_sort = [PASS_RDRAM1](PTR(OSTimer) a_, PTR(OSTimer) b_) {
        OSTimer* a = TO_PTR(OSTimer, a_);
        OSTimer* b = TO_PTR(OSTimer, b_);

        // Order by timestamp if the timers have different timestamps
        if (a->timestamp != b->timestamp) {
            return a->timestamp < b->timestamp;
        }

        // If they have the exact same timestamp then order by address instead
        return a < b;
    };

    // Ordered set of timers that are currently active
    std::set<PTR(OSTimer), decltype(timer_sort)> active_timers{timer_sort};
    
    // Lambda to process a timer action to handle adding and removing timers
    auto process_timer_action = [&](const Action& action) {
        // Determine the action type and act on it
        if (const auto* add_action = std::get_if<AddTimerAction>(&action)) {
            active_timers.insert(add_action->timer);
        } else if (const auto* remove_action = std::get_if<RemoveTimerAction>(&action)) {
            active_timers.erase(remove_action->timer);
        }
    };

    while (true) {
        // Empty the action queue
        Action cur_action;
        while (timer_context.action_queue.try_dequeue(cur_action)) {
            if (std::holds_alternative<StopTimerAction>(cur_action)) return;
            process_timer_action(cur_action);
        }

        // If there's no timer to act on, wait for one to come in from the action queue
        while (active_timers.empty()) {
            timer_context.action_queue.wait_dequeue(cur_action);
            if (std::holds_alternative<StopTimerAction>(cur_action)) return;
            process_timer_action(cur_action);
        }

        // Get the timer that's closest to running out
        PTR(OSTimer) cur_timer_ = *active_timers.begin();
        OSTimer* cur_timer = TO_PTR(OSTimer, cur_timer_);

        // Remove the timer from the queue (it may get readded if waiting is interrupted)
        active_timers.erase(cur_timer_);

        // Determine how long to wait to reach the timer's timestamp
        auto wait_duration = ticks_to_timepoint(cur_timer->timestamp) - std::chrono::high_resolution_clock::now();

        // Wait for either the duration to complete or a new action to come through
        if (wait_duration.count() >= 0 && timer_context.action_queue.wait_dequeue_timed(cur_action, wait_duration)) {
            if (std::holds_alternative<StopTimerAction>(cur_action)) return;
            // Timer was interrupted by a new action 
            // Add the current timer back to the queue (done first in case the action is to remove this timer)
            active_timers.insert(cur_timer_);
            // Process the new action
            process_timer_action(cur_action);
        }
        else {
            // Waiting for the timer completed, so send the timer's message to its message queue
            ultramodern::enqueue_external_message_src(cur_timer->mq, cur_timer->msg, false, ultramodern::EventMessageSource::Timer);
            // If the timer has a specified interval then reload it with that value
            if (cur_timer->interval != 0) {
                cur_timer->timestamp = cur_timer->interval + time_now();
                active_timers.insert(cur_timer_);
            }
        }
    }
}

void ultramodern::init_timers(RDRAM_ARG1) {
    if (frame_step::enabled()) return;
    timer_context.thread = std::thread{ timer_thread, PASS_RDRAM1 };
}

void ultramodern::join_timer_thread() {
    if (!timer_context.thread.joinable()) return;
    timer_context.action_queue.enqueue(StopTimerAction{});
    timer_context.thread.join();
}

uint32_t ultramodern::get_speed_multiplier() {
    return speed_multiplier;
}

std::chrono::high_resolution_clock::time_point ultramodern::get_start() {
    return start_time;
}

std::chrono::high_resolution_clock::duration ultramodern::time_since_start() {
    return std::chrono::high_resolution_clock::now() - start_time;
}

extern "C" u32 osGetCount() {
    uint64_t total_count = time_now();

    // Allow for overflows, which is how osGetCount behaves
    return (uint32_t)total_count;
}

extern "C" void osSetCount(u32 count) {
    assert(false);
}

extern "C" OSTime osGetTime() {
    uint64_t total_count = time_now() - ostime_offset;

    return total_count;
}

extern "C" void osSetTime(OSTime t) {
    ostime_offset = time_now() - t;
}

extern "C" int osSetTimer(RDRAM_ARG PTR(OSTimer) t_, OSTime countdown, OSTime interval, PTR(OSMesgQueue) mq, OSMesg msg) {
    OSTimer* t = TO_PTR(OSTimer, t_);

    // Determine the time when this timer will trigger off
    if (countdown == 0) {
        // Set the timestamp based on the interval
        t->timestamp = interval + time_now();
    } else {
        t->timestamp = countdown + time_now();
    }
    t->interval = interval;
    t->mq = mq;
    t->msg = msg;

    if (ultramodern::frame_step::enabled()) {
        const auto end = logical_timers.begin() + logical_timer_count;
        auto slot = std::find(logical_timers.begin(), end, t_);
        if (slot == end) {
            if (logical_timer_count == logical_timers.size()) ultramodern::frame_step::fail("frame-step timer capacity exceeded");
            logical_timers[logical_timer_count++] = t_;
        }
        return 0;
    }
    timer_context.action_queue.enqueue(AddTimerAction{ t_ });

    return 0;
}

extern "C" int osStopTimer(RDRAM_ARG PTR(OSTimer) t_) {
    if (ultramodern::frame_step::enabled()) {
        const auto end = logical_timers.begin() + logical_timer_count;
        auto slot = std::find(logical_timers.begin(), end, t_);
        if (slot != end) *slot = logical_timers[--logical_timer_count];
        return 0;
    }
    timer_context.action_queue.enqueue(RemoveTimerAction{ t_ });

    // TODO don't blindly return 0 here; requires some response from the timer thread to know what the returned value was
    return 0;
}

#ifdef _WIN32

// The implementations of std::chrono::sleep_until and sleep_for were affected by changing the system clock backwards in older versions
// of Microsoft's STL. This was fixed as of Visual Studio 2022 17.9, but to be safe ultramodern uses Win32 Sleep directly.
void ultramodern::sleep_milliseconds(uint32_t millis) {
    Sleep(millis);
}

void ultramodern::sleep_until(const std::chrono::high_resolution_clock::time_point& time_point) {
    auto time_now = std::chrono::high_resolution_clock::now();
    if (time_point > time_now) {
        long long delta_ms = std::chrono::ceil<std::chrono::milliseconds>(time_point - time_now).count();
        // printf("Sleeping %lld %d ms\n", delta_ms, (uint32_t)delta_ms);
        Sleep(delta_ms);
    }
}

#else

void ultramodern::sleep_milliseconds(uint32_t millis) {
    std::this_thread::sleep_for(std::chrono::milliseconds{millis});
}

void ultramodern::sleep_until(const std::chrono::high_resolution_clock::time_point& time_point) {
    std::this_thread::sleep_until(time_point);
}

#endif
