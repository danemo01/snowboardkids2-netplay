#include "sk2_scheduler_timeline.hpp"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/scheduler_observer.hpp"
#include "json/json.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <new>
#include <set>
#include <thread>
#include <vector>

// Exercise real semaphore baton transfers and priority/message queues. Only
// the generated guest entry dispatcher is absent from this focused fixture.
extern thread_local bool is_game_thread;
extern thread_local PTR(OSThread) thread_self;
void resume_thread(OSThread*);
std::atomic_bool exited{false};
namespace ultramodern { void quit() { exited.store(true); } }
void run_thread_function(std::uint8_t*, std::uint64_t, std::uint64_t, std::uint64_t) {
    throw std::runtime_error("fixture must not enter generated guest code");
}
thread_local bool count_allocations = false;
thread_local std::size_t allocations = 0;
void* operator new(std::size_t size) {
    if (count_allocations) ++allocations;
    if (void* memory = std::malloc(size ? size : 1)) return memory;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {
using namespace ultramodern;
using nlohmann::json;
namespace det = sk2::determinism;
constexpr s32 queue = static_cast<s32>(0x80001000u), buffer = static_cast<s32>(0x80001100u);
constexpr s32 self_address = static_cast<s32>(0x80002000u), peer_address = static_cast<s32>(0x80002400u);
void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
std::vector<json> load(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::vector<json> rows;
    std::string line;
    while (std::getline(file, line)) rows.push_back(json::parse(line));
    require(rows.size() >= 2 && rows.front()["format"] == "sk2-scheduler" && rows.back()["type"] == "end", "missing sidecar framing");
    require(rows.back()["records"] == rows.size() - 2, "footer count does not match capture");
    for (std::size_t index = 1; index + 1 < rows.size(); ++index)
        require(rows[index]["seq"] == index - 1, "concurrent reservation has missing/uninitialized slot");
    return rows;
}
void guest_identity(s32 address, int id, std::uint64_t generation) {
    thread_self = address;
    ::is_game_thread = true;
    set_message_producer_identity({MessageProducerRole::guest, id, generation});
}
void callback_lifetime() {
    struct Context {
        std::atomic<bool> entered{false}, release{false}, stopped{false};
        std::atomic<unsigned> writes{0};
    } context;
    set_scheduler_observer([](void* opaque, const SchedulerEvent&) noexcept {
        auto& state = *static_cast<Context*>(opaque);
        state.entered.store(true);
        state.entered.notify_all();
        state.release.wait(false);
        if (state.stopped.load()) std::terminate();
        state.writes.fetch_add(1);
    }, &context);
    std::thread producer([] { emit_scheduler_event({SchedulerEventKind::task_begin}); });
    context.entered.wait(false);
    std::thread closer([&] {
        set_scheduler_observer(nullptr, nullptr);
        context.stopped.store(true);
    });
    while (scheduler_observer_enabled()) std::this_thread::yield();
    const bool returned_early = context.stopped.load();
    // Stop cannot finish while the admitted callback is parked.
    context.release.store(true);
    context.release.notify_all();
    producer.join();
    closer.join();
    require(!returned_early && context.stopped.load() && context.writes.load() == 1,
            "stop did not drain admitted callback");
    std::thread late([] {
        for (int event = 0; event < 128; ++event)
            emit_scheduler_event({SchedulerEventKind::task_begin});
    });
    late.join();
    require(context.writes.load() == 1, "closed callback context mutated after stop returned");
}
void queue_and_baton(const std::filesystem::path& path) {
    require(det::start_scheduler_timeline(path, 2, "associated-v4.jsonl"), "cannot start scheduler fixture");
    std::vector<std::uint8_t> memory(65536);
    auto* rdram = memory.data();
    UltraThreadContext self_context, peer_context;
    self_context.message_generation = 7;
    peer_context.message_generation = 9;
    auto* self = TO_PTR(OSThread, self_address);
    auto* peer = TO_PTR(OSThread, peer_address);
    self->id = 5; self->priority = 8; self->context = &self_context;
    peer->id = 10; peer->priority = 4; peer->context = &peer_context;
    guest_identity(self_address, 5, 7);
    set_message_queue_control({});
    require(next_message_thread_generation(1234) != 0, "standalone timeline lost thread generations");
    osCreateMesgQueue(rdram, queue, buffer, 1);
    schedule_running_thread(rdram, peer_address);
    std::atomic<bool> peer_ok{true};
    std::thread worker([&] {
        guest_identity(peer_address, 10, 9);
        peer_context.running.wait();
        if (osSendMesg(rdram, queue, 111, OS_MESG_NOBLOCK) != 0) peer_ok = false;
        if (osRecvMesg(rdram, queue, NULLPTR, OS_MESG_NOBLOCK) != 0) peer_ok = false;
        // Main has now consumed its final message and is waiting for us.
        resume_thread(self);
    });
    {
        SchedulerCallsite callsite{0x80012348};
        require(osRecvMesg(rdram, queue, NULLPTR, OS_MESG_BLOCK) == 0, "blocking receive failed");
    }
    require(osSendMesg(rdram, queue, 222, OS_MESG_NOBLOCK) == 0, "queue fill failed");
    require(osSendMesg(rdram, queue, 333, OS_MESG_BLOCK) == 0, "blocking send failed");
    require(osRecvMesg(rdram, queue, NULLPTR, OS_MESG_NOBLOCK) == 0, "final pop failed");
    run_next_thread_and_wait(rdram);
    worker.join();
    require(peer_ok.load(), "peer queue operations failed");
    // Concurrent actual native ingress, distinct producer streams, no guest RAM.
    std::vector<std::thread> producers;
    for (int producer = 0; producer < 4; ++producer) producers.emplace_back([=] {
        ::is_game_thread = false;
        set_message_producer_identity({MessageProducerRole::gfx, producer, 1});
        scheduler_set_task({static_cast<std::uint64_t>(producer + 1), 0x80003000u, 1, 0x80004000u});
        for (int message = 0; message < 8; ++message)
            enqueue_external_message(queue, 6, message % 2 != 0, false);
    });
    for (auto& producer : producers) producer.join();
    osRecvMesg(rdram, queue, NULLPTR, OS_MESG_NOBLOCK);
    wait_for_external_message_timed(rdram, 0); // Explicit empty timed drain.
    for (int frame = 0; frame < 3; ++frame) { det::scheduler_input_prepare(); det::scheduler_input_end(); }
    det::scheduler_input_prepare(); // Inclusive frame2 closes BEFORE frame3.
    require(!scheduler_observer_enabled(), "frame limit did not close");
    require(det::stop_scheduler_timeline(), "bounded fixture incomplete");
    const auto rows = load(path);
    require(rows.back()["reason"] == "frame_limit" && rows.back()["window_closed"] == true, "frame limit footer wrong");
    bool recv_block = false, send_block = false, null_pop = false, empty = false, wake = false, baton = false, callsite = false;
    unsigned peer_runnable = 0;
    std::set<std::uint64_t> begins, ends, attempts;
    for (std::size_t index = 1; index + 1 < rows.size(); ++index) {
        const auto& row = rows[index];
        const auto kind = row.at("kind").get<std::string>();
        if (kind == "block_recv") recv_block = row["thread"] == 5 && row["occupancy_before"] == 0;
        if (kind == "block_send") send_block = row["thread"] == 5 && row["occupancy_before"] == 1;
        if (kind == "queue_receive" && row["message"] == 222)
            null_pop = row["thread"] == 10 && row["occupancy_before"] == 1 && row["occupancy_after"] == 0 && row["queue_generation"] == 1;
        if (kind == "drain_end" && row["count"] == 0) empty = true;
        if (kind == "queue_send" && row["message"] == 111)
            wake = row["peer_thread"] == 5 && row["peer_generation"] == 7 && row["occupancy_after"] == 1;
        if (kind == "baton" && row["thread"] == 10 && row["peer_thread"] == 5)
            baton = row["generation"] == 9 && row["peer_generation"] == 7;
        if (kind == "runnable" && row["peer_thread"] == 10 && row["peer_generation"] == 9) ++peer_runnable;
        if (kind == "drain_begin" && row["api"] == "recv" && row["callsite_pc"] == 0x80012348)
            callsite = row["requested_queue"] == static_cast<std::uint32_t>(queue);
        const auto correlation = row.at("correlation").get<std::uint64_t>();
        if (kind == "enqueue_begin") {
            begins.insert(correlation);
            require(row["lane"] == "native" && row["task_id"] != 0 && row["occupancy_before"] == -1 && row["enqueued_generation"] == 1,
                    "native ingress read RAM or lost task/lifetime identity");
        }
        if (kind == "enqueue_end") ends.insert(correlation);
        if ((kind == "queue_send" || kind == "queue_send_fail") && row["producer_role"] == 3) attempts.insert(correlation);
    }
    require(recv_block && send_block && null_pop && empty && wake && baton && callsite, "queue/handoff timeline evidence missing");
    require(peer_runnable == 3, "preemption return-to-runnable transitions missing");
    require(begins.size() == 32 && begins == ends && begins == attempts, "native publication and actual insertion attempts do not join");
    thread_self = NULLPTR;
}
void concurrent_snapshots(const std::filesystem::path& path) {
    require(det::start_scheduler_timeline(path, 2), "cannot start concurrent fixture");
    std::atomic<bool> go{false};
    std::vector<std::thread> workers;
    for (int thread = 0; thread < 4; ++thread) workers.emplace_back([&, thread] {
        scheduler_set_identity({MessageProducerRole::timer, thread, 1});
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        count_allocations = true;
        for (int event = 0; event < 512; ++event) {
            SchedulerEvent value{SchedulerEventKind::task_begin};
            value.task = {static_cast<std::uint64_t>(thread * 512 + event + 1), 0, 0, 0};
            emit_scheduler_event(value);
        }
        count_allocations = false;
        if (allocations) std::terminate();
    });
    go.store(true, std::memory_order_release);
    for (std::uint64_t update = 0; update < 1000; ++update) {
        const auto frame = update % 3;
        scheduler_input_anchor(frame, frame % 2 != 0);
    }
    for (auto& worker : workers) worker.join();
    require(det::stop_scheduler_timeline(), "concurrent fixture incomplete");
    const auto rows = load(path);
    require(rows.back()["reason"] == "game_stop" && rows.back()["window_closed"] == false && rows.back()["complete"] == true,
            "early normal stop conflated with frame-limit completion");
    std::set<std::uint64_t> ids;
    for (std::size_t index = 1; index + 1 < rows.size(); ++index) {
        const auto& row = rows[index];
        ids.insert(row["task_id"].get<std::uint64_t>());
        if (row["input_started"] == true)
            require(row["phase"] == (row["frame"].get<std::uint64_t>() % 2 ? "post_input" : "pre_input"), "torn input snapshot");
        else require(row["frame"] == 0 && row["phase"] == "boot", "invalid boot snapshot");
    }
    require(ids.size() == 2048, "concurrent reservations overwrote records");
    const auto identity_path = path.string() + ".identity";
    require(det::start_scheduler_timeline(identity_path, 2), "cannot start identity overflow fixture");
    require(!det::stop_scheduler_timeline(true), "identity registry loss silently accepted");
    const auto identity_rows = load(identity_path);
    require(identity_rows.back()["identity_overflow"] == true && identity_rows.back()["reason"] == "identity_overflow" &&
            identity_rows.back()["complete"] == false, "identity overflow footer wrong");
    std::filesystem::remove(identity_path);
    const auto max_path = path.string() + ".max";
    require(det::start_scheduler_timeline(max_path, det::scheduler_last_frame_max), "maximum frame rejected");
    scheduler_input_anchor(det::scheduler_last_frame_max, true);
    emit_scheduler_event({SchedulerEventKind::input_end});
    require(det::stop_scheduler_timeline(), "maximum anchor fixture incomplete");
    const auto max_rows = load(max_path);
    require(max_rows[1]["frame"] == det::scheduler_last_frame_max && max_rows[1]["phase"] == "post_input", "encoded frame truncated");
    std::filesystem::remove(max_path);
}
void capacity_and_exclusive(const std::filesystem::path& path) {
    require(det::start_scheduler_timeline(path, 0), "cannot start capacity fixture");
    for (std::size_t index = 0; index < det::scheduler_timeline_capacity + 3; ++index)
        emit_scheduler_event({SchedulerEventKind::task_begin});
    require(!det::stop_scheduler_timeline(), "overflow silently accepted");
    // Only parse the small footer; this case measures boundedness, not JSON throughput.
    std::ifstream file(path);
    std::string line, last;
    while (std::getline(file, line)) last = std::move(line);
    const auto footer = json::parse(last);
    require(footer["records"] == det::scheduler_timeline_capacity && footer["overflow"] == 3 && footer["reason"] == "overflow" && footer["complete"] == false,
            "overflow count/completeness wrong");
    const auto size = std::filesystem::file_size(path);
    require(!det::start_scheduler_timeline(path, 0), "existing timeline overwritten");
    require(std::filesystem::file_size(path) == size, "exclusive creation changed existing output");
    bool rejected = false;
    try { det::start_scheduler_timeline(path, det::scheduler_last_frame_max + 1); }
    catch (const std::runtime_error&) { rejected = true; }
    require(rejected, "unrepresentable frame bound accepted");
}
}
int main() {
    const auto prefix = std::filesystem::temp_directory_path() /
        ("sk2-scheduler-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto queue_path = prefix.string() + "-queue.jsonl";
    const auto concurrent_path = prefix.string() + "-concurrent.jsonl";
    const auto capacity_path = prefix.string() + "-capacity.jsonl";
    try {
        callback_lifetime();
        queue_and_baton(queue_path);
        concurrent_snapshots(concurrent_path);
        capacity_and_exclusive(capacity_path);
        for (const auto& path : {queue_path, concurrent_path, capacity_path}) std::filesystem::remove(path);
        std::cout << "scheduler timeline tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        det::stop_scheduler_timeline();
        std::cerr << "scheduler timeline test: " << error.what() << '\n';
        return 1;
    }
}
