#include "ultramodern/ultramodern.hpp"
#include <atomic>

#include <array>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

std::atomic_bool exited{false};
// Nonblocking queue tests use real message storage/ingress/delivery. A
// runnable guest scheduler is deliberately not part of this focused fixture.
namespace {
thread_local bool game_thread = true;
std::array<ultramodern::MessageDelivery, 128> records{};
std::size_t record_count = 0;
const auto consumer_thread = std::this_thread::get_id();
void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
void capture(void*, std::uint8_t*, const ultramodern::MessageDelivery& delivery) noexcept {
    if (std::this_thread::get_id() != consumer_thread || record_count == records.size()) std::terminate();
    records[record_count++] = delivery;
}
constexpr s32 queue = static_cast<s32>(0x80001000u);
constexpr s32 buffer = static_cast<s32>(0x80001100u);
void enqueue_from_native(ultramodern::MessageProducerRole role, ultramodern::EventMessageSource source,
                         s32 message) {
    std::thread producer([=] {
        game_thread = false;
        ultramodern::set_message_producer_identity({role, 0, role == ultramodern::MessageProducerRole::unknown ? 0u : 1u});
        ultramodern::enqueue_external_message_src(queue, message, false, source);
    });
    producer.join();
}
} // namespace
namespace ultramodern {
void quit() { exited.store(true); }
bool is_game_thread() { return game_thread; }
PTR(OSThread) this_thread() { return 0; }
bool thread_queue_empty(RDRAM_ARG PTR(PTR(OSThread))) { return true; }
void thread_queue_insert(RDRAM_ARG PTR(PTR(OSThread)), PTR(OSThread)) { throw std::runtime_error("unexpected blocking scheduler path"); }
PTR(OSThread) thread_queue_pop(RDRAM_ARG PTR(PTR(OSThread))) { throw std::runtime_error("unexpected blocked receiver"); }
void schedule_running_thread(RDRAM_ARG PTR(OSThread)) { throw std::runtime_error("unexpected scheduling"); }
void run_next_thread_and_wait(RDRAM_ARG1) { throw std::runtime_error("unexpected wait"); }
void resume_thread_and_wait(RDRAM_ARG OSThread*) { throw std::runtime_error("unexpected restored-park hand-off"); }
void check_running_queue(RDRAM_ARG1) {}
}

int main() {
    using namespace ultramodern;
    try {
        std::vector<std::uint8_t> memory(65536);
        auto* rdram = memory.data();
        set_message_delivery_observer(capture, nullptr);
        set_message_queue_control({});
        const auto generation = next_message_thread_generation(6);
        require(generation == 1 && next_message_thread_generation(6) == 2, "guest thread recreation not tracked");
        set_message_producer_identity({MessageProducerRole::guest, 6, generation});
        osCreateMesgQueue(rdram, queue, buffer, 1);
        require(osSendMesg(rdram, queue, 100, OS_MESG_NOBLOCK) == 0, "direct send failed");
        require(records[0].context == MessageDeliveryContext::send && records[0].queue_generation == 1 &&
                records[0].consumer.thread == 6 && records[0].os_call == 1, "guest call identity missing");
        enqueue_from_native(MessageProducerRole::sp_task, EventMessageSource::Sp, 200);
        require(record_count == 1, "native producer invoked serialized observer");
        wait_for_external_message(rdram);
        const auto retry = records[1];
        require(retry.outcome == MessageDeliveryOutcome::requeue && retry.attempt == 0 &&
                retry.producer.role == MessageProducerRole::sp_task && retry.source == 1,
                "full queue did not record SP requeue");
        s32 received = static_cast<s32>(0x80001200u);
        require(osRecvMesg(rdram, queue, received, OS_MESG_NOBLOCK) == 0, "existing message not consumed");
        require(records[2].outcome == MessageDeliveryOutcome::requeue && records[2].attempt == 1 &&
                records[2].request == retry.request && records[2].correlation == retry.correlation &&
                records[2].context == MessageDeliveryContext::drain_recv && records[2].os_call == 2,
                "drain retry lost identity");
        wait_for_external_message_timed(rdram, 1);
        const auto delivered = records[3];
        require(delivered.outcome == MessageDeliveryOutcome::deliver && delivered.attempt == 2 &&
                delivered.request == retry.request && delivered.correlation == retry.correlation &&
                delivered.context == MessageDeliveryContext::timed_wait, "timed delivery retry identity incorrect");
        enqueue_from_native(MessageProducerRole::vi, EventMessageSource::Vi, 300);
        wait_for_external_message(rdram);
        require(records[4].outcome == MessageDeliveryOutcome::drop && records[4].source == 4,
                "full nonrequeue queue did not log drop");
        enqueue_from_native(MessageProducerRole::gfx, EventMessageSource::Sp, 400);
        osCreateMesgQueue(rdram, queue, buffer, 1);
        wait_for_external_message(rdram);
        require(records[5].outcome == MessageDeliveryOutcome::deliver &&
                records[5].enqueued_generation == 1 && records[5].queue_generation == 2,
                "recreated queue lifetime mismatch hidden");
        require(records[5].source == retry.source && records[5].producer.role != retry.producer.role &&
                records[5].request == retry.request, "same-source producer streams not distinguished");
        require(TO_PTR(OSMesgQueue, queue)->validCount == 1, "delivery confused with receiver consumption");
        require(osRecvMesg(rdram, queue, received, OS_MESG_NOBLOCK) == 0, "recreated message unavailable");
        enqueue_from_native(MessageProducerRole::unknown, EventMessageSource::Pi, 500);
        wait_for_external_message(rdram);
        require(records[6].producer.role == MessageProducerRole::unknown && records[6].request == 0 &&
                records[6].producer.generation == 0, "unknown producer fabricated portable identity");
        require(osJamMesg(rdram, queue, 600, OS_MESG_NOBLOCK) == -1, "full raw jam did not fail");
        require(records[7].context == MessageDeliveryContext::jam && records[7].source == 255 &&
                records[7].outcome == MessageDeliveryOutcome::drop && records[7].jam, "raw jam result missing");
        // The checkpoint `message_queues` snapshot also holds the thread generation registry: a thread recreated in a
        // restored branch gets the generation the original run gave it, and a malformed snapshot changes nothing.
        std::vector<std::uint8_t> snapshot;
        frame_step::message_state_save(snapshot);
        require(next_message_thread_generation(10) == 1 && next_message_thread_generation(6) == 3,
                "thread generation registry fixture did not advance");
        auto truncated = snapshot;
        truncated.pop_back();
        require(!frame_step::message_state_restore(truncated) && next_message_thread_generation(6) == 4,
                "a malformed message state changed the thread generation registry");
        require(frame_step::message_state_restore(snapshot), "a valid message state was refused");
        require(next_message_thread_generation(10) == 1 && next_message_thread_generation(6) == 3,
                "the thread generation registry was not rewound");
        set_message_delivery_observer(nullptr, nullptr);
        std::cout << "message delivery audit tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "message delivery audit test: " << error.what() << '\n';
        return 1;
    }
}
