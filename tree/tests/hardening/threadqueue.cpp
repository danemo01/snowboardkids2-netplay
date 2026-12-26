// ultramodern::thread_queue_remove against queues in a fake RDRAM: head, middle, tail, absent, single element, empty and
// null queue, on a message-queue style list and on the run queue, plus the remove + insert pair osSetThreadPri performs.
// Only threadqueue.cpp is linked. A removal that does not terminate (the defect this fixture was written for walked from
// the queue head on every pass) is turned into a failure by a watchdog.
#include "ultramodern/ultramodern.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr std::uint32_t ram_base = 0x80000000u;
constexpr std::size_t ram_bytes = 0x10000;
std::vector<std::uint8_t> ram(ram_bytes);
std::uint8_t* rdram = ram.data();

// A guest list head (as OSMesgQueue::blocked_on_recv is) and five thread records.
constexpr PTR(PTR(OSThread)) guest_queue = static_cast<PTR(PTR(OSThread))>(ram_base + 0x1000u);
constexpr PTR(OSThread) thread_at(unsigned index) { return static_cast<PTR(OSThread)>(ram_base + 0x2000u + index * 0x100u); }
constexpr unsigned A = 0, B = 1, C = 2, D = 3, E = 4;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
OSThread* thread(unsigned index) { return TO_PTR(OSThread, thread_at(index)); }

void reset() {
    while (!ultramodern::thread_queue_empty(rdram, ultramodern::running_queue)) ultramodern::thread_queue_pop(rdram, ultramodern::running_queue);
    std::memset(rdram, 0, ram_bytes);
    for (unsigned index = 0; index < 5; ++index) thread(index)->id = static_cast<OSId>(index + 1);
}
void insert(PTR(PTR(OSThread)) queue, unsigned index, OSPri priority) {
    thread(index)->priority = priority;
    ultramodern::thread_queue_insert(rdram, queue, thread_at(index));
}
// The queue from head to tail, by walking `next` from the head the public API reports.
std::vector<unsigned> order(PTR(PTR(OSThread)) queue) {
    std::vector<unsigned> result;
    for (PTR(OSThread) current = ultramodern::thread_queue_peek(rdram, queue); current != NULLPTR; current = TO_PTR(OSThread, current)->next) {
        require(result.size() < 8, "queue walk does not end");
        result.push_back(static_cast<unsigned>((static_cast<std::uint32_t>(current) - static_cast<std::uint32_t>(thread_at(0))) / 0x100u));
    }
    return result;
}
std::string text(const std::vector<unsigned>& list) {
    std::string result = "[";
    for (const auto index : list) result += static_cast<char>('A' + index);
    return result + "]";
}
void expect(PTR(PTR(OSThread)) queue, const std::vector<unsigned>& wanted, const std::string& where) {
    const auto got = order(queue);
    require(got == wanted, where + ": queue is " + text(got) + ", expected " + text(wanted));
}
bool remove(PTR(PTR(OSThread)) queue, unsigned index) { return ultramodern::thread_queue_remove(rdram, queue, thread_at(index)); }

void cases(PTR(PTR(OSThread)) queue, const std::string& name) {
    // Three queued threads, highest priority first.
    const auto fill = [&] { reset(); insert(queue, C, 10); insert(queue, A, 30); insert(queue, B, 20); expect(queue, {A, B, C}, name + " fill"); };

    fill();
    require(remove(queue, A), name + ": head removal reported absent");
    expect(queue, {B, C}, name + " after head removal");
    // The removed thread keeps its `queue` field: osSetThreadPri reads it again for the re-insertion (threads.cpp).
    require(thread(A)->queue == queue, name + ": removal changed the thread's queue field");

    fill();
    require(remove(queue, B), name + ": middle removal reported absent");
    expect(queue, {A, C}, name + " after middle removal");
    require(thread(A)->next == thread_at(C), name + ": the predecessor does not link past the removed thread");

    fill();
    require(remove(queue, C), name + ": tail removal reported absent");
    expect(queue, {A, B}, name + " after tail removal");
    require(thread(B)->next == NULLPTR, name + ": the new tail still links to the removed thread");

    fill();
    require(!remove(queue, D), name + ": a thread that is not queued was reported removed");
    expect(queue, {A, B, C}, name + " after an absent removal");

    reset();
    insert(queue, E, 5);
    require(remove(queue, E), name + ": single-element removal reported absent");
    require(ultramodern::thread_queue_empty(rdram, queue), name + ": queue not empty after removing its only thread");
    require(!remove(queue, E), name + ": removal from an empty queue reported success");

    // Every element in turn, then the queue works again.
    fill();
    require(remove(queue, B) && remove(queue, C) && remove(queue, A), name + ": removing all three failed");
    require(ultramodern::thread_queue_empty(rdram, queue), name + ": queue not empty after removing all");
    insert(queue, D, 7);
    expect(queue, {D}, name + " reuse");
    require(ultramodern::thread_queue_pop(rdram, queue) == thread_at(D) && thread(D)->queue == NULLPTR, name + ": pop after removals");

    // osSetThreadPri on a queued thread that is not the caller: new priority, remove, insert into the same queue.
    fill();
    thread(C)->priority = 40;
    require(thread(C)->queue == queue && remove(queue, C), name + ": re-prioritised thread not found");
    ultramodern::thread_queue_insert(rdram, thread(C)->queue, thread_at(C));
    expect(queue, {C, A, B}, name + " after raising the tail's priority");
    thread(C)->priority = 25;
    require(remove(queue, C), name + ": re-prioritised head not found");
    ultramodern::thread_queue_insert(rdram, thread(C)->queue, thread_at(C));
    expect(queue, {A, C, B}, name + " after lowering the head's priority");
}
} // namespace

int main() {
    std::atomic<bool> finished{false};
    std::thread watchdog([&] {
        for (int waited = 0; waited < 100 && !finished.load(); ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!finished.load()) {
            std::cerr << "thread queue test failed: thread_queue_remove did not terminate within 5 s\n";
            std::_Exit(2);
        }
    });
    int result = 0;
    try {
        cases(guest_queue, "guest queue");
        cases(ultramodern::running_queue, "run queue");
        // A thread in no queue at all (popped, or never started): its queue field is null.
        reset();
        require(!ultramodern::thread_queue_remove(rdram, NULLPTR, thread_at(A)), "removal from a null queue reported success");
        std::cout << "thread queue tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "thread queue test failed: " << error.what() << '\n';
        result = 1;
    }
    finished.store(true);
    watchdog.join();
    return result;
}
