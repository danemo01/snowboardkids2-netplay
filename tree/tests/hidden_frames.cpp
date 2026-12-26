// Hidden frames against the real gfx thread (ultramodern/src/events.cpp), task submission, virtual VI, audio accounting and
// frame-step coordinator. Replaced: generated guest code (a miniature main/display pair that follows the game's
// pipeline), the renderer (a recording fake), the RSP audio microcode (a counter that writes guest memory), the host audio
// device (a recording callback).
//
// The parent (`--hidden-frames`) starts this program twice as a child (`--hidden-run MODE FILE`), because one process hosts
// one frame-step session: once with every frame visible and once with a mixture of hidden and visible frames, and
// compares what the simulation produced BY VALUE (guest memory log, message deliveries, logical audio, clock) while the
// device-side records (renderer calls, audio device queue) are checked against the hidden/visible schedule.
//
// Guest pipeline (the game's shape, see ultramodern/frame_step.hpp "hidden"): the display thread waits for a VI tick, submits
// the display list the main thread built in the PREVIOUS frame (so a list is submitted in the next frame's window, before that
// frame is admitted), then wakes main; main waits for that wake, is admitted (`input_boundary`), builds list `frame`, queues one
// audio buffer, and completes the frame.
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/renderer_context.hpp"
#include "ultramodern/rsp.hpp"
#include "ultramodern/extensions.h"
#include "ultramodern/error_handling.hpp"
#include "ultramodern/message_observer.hpp"
#include "blockingconcurrentqueue.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <filesystem>
#include <unistd.h>
#include <string>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <sys/wait.h>
#endif

std::atomic_bool exited{false};
moodycamel::LightweightSemaphore graphics_shutdown_ready;

namespace {
using namespace ultramodern;
namespace step = ultramodern::frame_step;
using namespace std::chrono_literals;

constexpr s32 vi_queue = static_cast<s32>(0x80001000u), vi_buffer = static_cast<s32>(0x80001100u);
constexpr s32 sp_queue = static_cast<s32>(0x80001200u), sp_buffer = static_cast<s32>(0x80001300u);
constexpr s32 dp_queue = static_cast<s32>(0x80001400u), dp_buffer = static_cast<s32>(0x80001500u);
constexpr s32 main_queue = static_cast<s32>(0x80001600u), main_buffer = static_cast<s32>(0x80001700u);
constexpr s32 message_slot = static_cast<s32>(0x80001800u);
constexpr s32 gfx_task = static_cast<s32>(0x80002000u), audio_task = static_cast<s32>(0x80002100u);
constexpr s32 audio_buffer = static_cast<s32>(0x80002400u);
constexpr s32 idle_thread = static_cast<s32>(0x80003000u), main_thread = static_cast<s32>(0x80003400u);
constexpr s32 display_thread = static_cast<s32>(0x80003800u);
// Simulation log: words in guest memory, hashed by the driver at every frontier.
constexpr std::uint32_t log_base = 0x80008000u;
constexpr std::uint32_t pending_word = log_base + 0x00, audio_runs_word = log_base + 0x04, sp_word = log_base + 0x08,
                        dp_word = log_base + 0x0C, frame_log = log_base + 0x100; // 8 words per frame
constexpr std::size_t log_bytes = 0x1000;

std::uint8_t* memory = nullptr;
std::atomic<bool> guest_failed{false};

std::uint32_t& word(std::uint32_t address) { return *reinterpret_cast<std::uint32_t*>(memory + (address & 0x1FFFFFFFu)); }

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
template<class Predicate> void until(Predicate predicate, const char* message) {
    const auto deadline = std::chrono::steady_clock::now() + 5000ms;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error(message);
        std::this_thread::sleep_for(1ms);
    }
}

// ---- device side: what the renderer and the host audio device were asked to do ---------------------------------------
struct Device {
    std::mutex lock;
    std::vector<std::uint32_t> drawn, hidden_drawn;   // display lists handed to the renderer
    std::atomic<std::uint64_t> screens{0}, redraws{0}, audio_buffers{0}, audio_tasks{0};
    std::atomic<bool> may_write{false};               // the fake renderer's answer to writes_guest_memory()
    std::atomic<std::uint64_t> write_calls{0};        // what it reports as guest writes
} device;

class FakeRenderer final : public renderer::RendererContext {
public:
    FakeRenderer() { setup_result = renderer::SetupResult::Success; chosen_api = renderer::GraphicsApi::Auto; }
    bool valid() override { return true; }
    bool update_config(const renderer::GraphicsConfig&, const renderer::GraphicsConfig&) override { return true; }
    void enable_instant_present() override {}
    void send_dl(const OSTask* task) override {
        std::lock_guard guard(device.lock);
        device.drawn.push_back(static_cast<std::uint32_t>(task->t.data_ptr));
        if (device.write_calls.load() == 0 && tripwire_after && device.drawn.size() >= tripwire_after) device.write_calls.store(1);
    }
    void send_dummy_workload(uint32_t) override {}
    void update_screen() override { device.screens.fetch_add(1); }
    void redraw_cached() override { device.redraws.fetch_add(1); }
    void shutdown() override {}
    uint32_t get_display_framerate() const override { return 60; }
    float get_resolution_scale() const override { return 1.0f; }
    bool writes_guest_memory() const override { return device.may_write.load(); }
    void guest_memory_writes(uint64_t& calls, uint64_t& bytes) const override { calls = device.write_calls.load(); bytes = calls * 64; }
    static inline std::size_t tripwire_after = 0;
};

// ---- guests ---------------------------------------------------------------------------------------------------------
void main_guest(std::uint8_t* rdram) {
    for (std::uint32_t frame = 1;; ++frame) {
        osRecvMesg(rdram, main_queue, message_slot, OS_MESG_BLOCK);   // A: the display thread's wake (after a VI)
        step::input_boundary(rdram);                                    // B: admission
        const std::uint32_t entry = frame_log + 32 * frame;
        word(entry + 0) = frame;
        word(entry + 4) = get_remaining_audio_bytes();                  // guest-visible logical audio before this frame's buffer
        word(entry + 8) = static_cast<std::uint32_t>(step::ticks());
        word(entry + 12) = word(sp_word);
        word(entry + 16) = word(dp_word);
        word(entry + 20) = word(audio_runs_word);
        queue_audio_buffer(rdram, audio_buffer, 8192); // more than a VI drains, so the logical queue grows frame by frame
        word(pending_word) = frame;                                     // the display list of this frame, submitted at the next VI
        step::frame_complete();
    }
}
void display_guest(std::uint8_t* rdram) {
    for (;;) {
        osRecvMesg(rdram, vi_queue, message_slot, OS_MESG_BLOCK);
        const std::uint32_t pending = word(pending_word);
        auto* audio = TO_PTR(OSTask, audio_task);
        std::memset(audio, 0, sizeof(OSTask));
        audio->t.type = M_AUDTASK;
        submit_rsp_task(rdram, audio_task);
        unsigned sp = 1;
        if (pending) {
            auto* task = TO_PTR(OSTask, gfx_task);
            std::memset(task, 0, sizeof(OSTask));
            task->t.type = M_GFXTASK;
            task->t.data_ptr = static_cast<s32>(pending);
            submit_rsp_task(rdram, gfx_task);
            word(pending_word) = 0;
            ++sp;
        }
        for (unsigned index = 0; index < sp; ++index) { osRecvMesg(rdram, sp_queue, message_slot, OS_MESG_BLOCK); ++word(sp_word); }
        if (pending) { osRecvMesg(rdram, dp_queue, message_slot, OS_MESG_BLOCK); ++word(dp_word); }
        osSendMesg(rdram, main_queue, 1, OS_MESG_BLOCK);
    }
}
void idle_guest(std::uint8_t* rdram) {
    osCreateMesgQueue(rdram, vi_queue, vi_buffer, 8);
    osCreateMesgQueue(rdram, sp_queue, sp_buffer, 8);
    osCreateMesgQueue(rdram, dp_queue, dp_buffer, 8);
    osCreateMesgQueue(rdram, main_queue, main_buffer, 8);
    osSetEventMesg(rdram, OS_EVENT_SP, sp_queue, 1);
    osSetEventMesg(rdram, OS_EVENT_DP, dp_queue, 1);
    osViSetEvent(rdram, vi_queue, 1, 1);
    osCreateThread(rdram, display_thread, 3, 3, 0, 0x8000F000, 3);
    osStartThread(rdram, display_thread);
    osCreateThread(rdram, main_thread, 2, 2, 0, 0x8000E000, 2);
    osStartThread(rdram, main_thread);
    osSetThreadPri(rdram, NULLPTR, 0);
    for (;;) {
        step::idle(rdram);
        check_running_queue(rdram);
    }
}

// ---- recording ------------------------------------------------------------------------------------------------------
std::mutex delivery_lock;
std::uint64_t delivery_hash = 1469598103934665603ull;
std::uint64_t delivery_count = 0;
void mix(std::uint64_t& hash, std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) hash = (hash ^ ((value >> shift) & 0xFF)) * 1099511628211ull;
}
// Logical identity of a delivery. Two fields are host-timing stamps, not canonical, and are excluded on purpose: `correlation`
// numbers messages by host ARRIVAL at the ingress (two native producers, the RSP task thread and the gfx thread, race) and
// `drain` numbers the ingress drain passes (how completions batch up). Both differ between two identical visible runs; the
// delivery order and every other field are canonical.
void capture(void*, std::uint8_t*, const MessageDelivery& value) noexcept {
    std::lock_guard guard(delivery_lock);
    for (const std::uint64_t field : {static_cast<std::uint64_t>(value.source), static_cast<std::uint64_t>(value.producer.role),
             static_cast<std::uint64_t>(value.producer.thread), value.producer.generation, value.request,
             static_cast<std::uint64_t>(value.attempt), value.enqueued_generation, value.registration_generation, value.task_id,
             static_cast<std::uint64_t>(value.task_address), static_cast<std::uint64_t>(value.task_type),
             static_cast<std::uint64_t>(value.task_data), static_cast<std::uint64_t>(value.queue), value.queue_generation,
             static_cast<std::uint64_t>(value.message), static_cast<std::uint64_t>(value.jam), static_cast<std::uint64_t>(value.requeue),
             static_cast<std::uint64_t>(value.outcome), static_cast<std::uint64_t>(value.context),
             static_cast<std::uint64_t>(value.consumer.role), static_cast<std::uint64_t>(value.consumer.thread),
             value.consumer.generation, value.os_call})
        mix(delivery_hash, field);
    ++delivery_count;
}
std::uint64_t memory_hash() {
    std::uint64_t hash = 1469598103934665603ull;
    for (std::size_t index = 0; index < log_bytes; ++index) hash = (hash ^ memory[(log_base & 0x1FFFFFFFu) + index]) * 1099511628211ull;
    return hash;
}

std::atomic<std::uint64_t> audio_device_calls{0};
void queue_samples(int16_t*, size_t) { audio_device_calls.fetch_add(1); }
void set_frequency(uint32_t) {}

std::unique_ptr<renderer::RendererContext> create_context(uint8_t*, renderer::WindowHandle, bool) {
    return std::make_unique<FakeRenderer>();
}

// ---- the child run --------------------------------------------------------------------------------------------------
struct Batch { std::uint64_t count, hidden; };
const std::vector<Batch> schedule_hidden = {{4, 4}, {5, 2}, {3, 0}, {1, 1}, {2, 1}, {3, 3}};
std::vector<Batch> schedule_for(bool hide) {
    std::vector<Batch> result = schedule_hidden;
    if (!hide) for (auto& batch : result) batch.hidden = 0;
    return result;
}

void run_batch(const Batch& batch) {
    const auto before = step::status();
    require(before.paused, "batch started while not paused");
    require(step::request_steps(batch.count, batch.hidden), "step request refused");
    until([&] { const auto now = step::status(); return now.paused && now.completed == before.completed + batch.count; }, "batch did not reach its frontier");
}

int child(const std::string& mode, const std::string& file) {
    const bool hide = mode == "hidden" || mode == "anyway";
    const bool anyway = mode == "anyway";
    const bool tripwire = mode == "tripwire";
    std::vector<std::uint8_t> rdram(0x40000);
    memory = rdram.data();
    step::enable();
    step::hidden::configure(!anyway); // anyway: a renderer that can write guest memory (the SK2_RT64_RENDER_TO_RAM=1 situation)
    device.may_write.store(anyway);
    if (tripwire) FakeRenderer::tripwire_after = 3;
    set_message_queue_control({});
    set_message_delivery_observer(capture, nullptr);
    init_thread_cleanup();
    audio_callbacks_t audio{};
    audio.queue_samples = queue_samples;
    audio.set_frequency = set_frequency;
    set_audio_callbacks(audio);
    renderer::callbacks_t renderer_callbacks{};
    renderer_callbacks.create_render_context = create_context;
    renderer::set_callbacks(renderer_callbacks);
    std::ofstream out(file);
    bool cleaned = false;
    const auto cleanup = [&] {
        if (cleaned) return;
        cleaned = true;
        quit();
        graphics_shutdown_ready.signal();
        join_event_threads();
        join_thread_cleaner_thread();
    };
    try {
        set_entrypoint_thread();
        init_events(memory, nullptr);
        osCreateThread(memory, idle_thread, 1, 1, 0, 0x8000D000, 2);
        osStartThread(memory, idle_thread);
        until([] { return step::status().paused || guest_failed.load(); }, "startup did not pause");
        require(!guest_failed.load(), "guest fixture failed");
        require(device.screens.load() < 1000, "boot");
        const auto boot_drawn = device.drawn.size();
        require(boot_drawn == 0, "boot drew a display list");
        if (tripwire) {
            // The renderer starts reporting a write into guest memory after its third list: the run must fail, closed.
            require(step::request_steps(8, 0), "tripwire step refused");
            until([] { return step::status().error[0] != 0; }, "renderer writes in frame-step mode did not fail the run");
            require(std::string(step::status().error).find("renderer wrote guest memory") != std::string::npos, "tripwire reason");
            require(step::hidden::counters().renderer_write_calls == 1, "tripwire counter");
            out << "tripwire ok\n";
            cleanup();
            return 0;
        }
        // Warm-up frame (visible): the boot already issued the tick that woke frame 1, so only from frame 2 on does every
        // frame have its own pre-admission tick. After it, frontier c = 1 with the list of frame 1 pending.
        run_batch({1, 0});
        std::uint64_t completed_before = step::status().completed;
        require(completed_before == 1, "warm-up frame");
        std::size_t batch_index = 0;
        for (const auto& batch : schedule_for(hide)) {
            const auto drawn_before = device.drawn.size();
            const auto screens_before = device.screens.load();
            const auto audio_before = audio_device_calls.load();
            const auto counters_before = step::hidden::counters();
            const auto vis_before = step::status().logical_vis;
            run_batch(batch);
            const auto status = step::status();
            const auto counters = step::hidden::counters();
            std::vector<std::uint32_t> drawn;
            {
                std::lock_guard guard(device.lock);
                drawn.assign(device.drawn.begin() + drawn_before, device.drawn.end());
            }
            // Device side expectations. Frontier c = completed_before; the batch's windows are frames c+1..c+N. Window j submits
            // the list built by frame c+j-1 (none for frame 0) and presents one screen update, hidden when j <= M.
            std::vector<std::uint32_t> expected;
            std::uint64_t hidden_lists = 0;
            for (std::uint64_t j = 1; j <= batch.count; ++j) {
                const std::uint64_t list = completed_before + j - 1;
                const bool is_hidden = j <= batch.hidden;
                if (list == 0) continue;
                if (is_hidden && !anyway) ++hidden_lists;
                else expected.push_back(static_cast<std::uint32_t>(list));
            }
            require(drawn == expected, mode + ": batch " + std::to_string(batch_index) + " handed the renderer the wrong display lists");
            require(status.logical_vis - vis_before == batch.count, "one virtual VI per frame expected");
            require(device.screens.load() - screens_before == batch.count - batch.hidden,
                    mode + ": presented screen updates do not match the schedule");
            require(counters.display_lists_skipped - counters_before.display_lists_skipped == hidden_lists, mode + ": skipped list count");
            std::uint64_t hidden_lists_anyway = 0;
            if (anyway) for (std::uint64_t j = 1; j <= batch.hidden; ++j) hidden_lists_anyway += (completed_before + j - 1) != 0;
            require(counters.display_lists_rendered_anyway - counters_before.display_lists_rendered_anyway == hidden_lists_anyway,
                    mode + ": rendered-anyway count");
            require(counters.screen_updates_skipped - counters_before.screen_updates_skipped == batch.hidden, mode + ": skipped screens");
            require(counters.frames - counters_before.frames == batch.hidden, mode + ": hidden frames admitted");
            // Frame j's audio buffer is queued post-admission, in frame j: hidden iff j <= M. Muted only when the device exists.
            require(audio_device_calls.load() - audio_before == batch.count - batch.hidden, mode + ": audio device queue calls");
            require(counters.audio_buffers_muted - counters_before.audio_buffers_muted == batch.hidden, mode + ": muted audio buffers");
            require(counters.pending == 0, "hidden frames still pending at the frontier");
            out << "sim " << batch_index << " completed=" << status.completed << " ticks=" << status.logical_ticks
                << " vis=" << status.logical_vis << " memory=" << std::hex << memory_hash() << std::dec
                << " audio_bytes=" << get_remaining_audio_bytes() << " deliveries=" << delivery_count << ":" << std::hex << delivery_hash << std::dec << "\n";
            out << "dev " << batch_index << " lists=" << drawn.size() << " screens=" << device.screens.load() - screens_before
                << " audio=" << audio_device_calls.load() - audio_before << "\n";
            completed_before = status.completed;
            ++batch_index;
            // The paused-UI redraw keeps working after hidden frames (the host VI thread requests one every ~16.7 ms).
            const auto redraws = device.redraws.load();
            until([&] { return device.redraws.load() > redraws; }, "cached redraw stopped working after a batch");
        }
        // A task in flight across the boundary keeps the mode it was submitted with: the list built by the last frame of the
        // final batch (frame c) was not submitted yet. A later visible batch submits it visibly.
        const auto last = completed_before;
        const auto drawn_before = device.drawn.size();
        run_batch({1, 0});
        {
            std::lock_guard guard(device.lock);
            require(device.drawn.size() == drawn_before + 1 && device.drawn.back() == last, "in-flight list was not drawn visibly by the next batch");
        }
        // restore-like reset: counters_set clears an outstanding hidden request (restore must never leak the mode)
        const auto counters = step::counters_get();
        const auto base = step::status().completed;
        require(step::request_steps(2, 2), "step refused");
        until([&] { return step::status().paused && step::status().completed == base + 2; }, "batch");
        step::counters_set(counters);
        require(!step::hidden::active(), "a restored branch must be visible");
        require(step::hidden::counters().pending == 0, "restore left hidden frames pending");
        out << "end ok\n";
        cleanup();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "hidden-frames child (" << mode << "): " << error.what() << '\n';
        try { cleanup(); } catch (...) {}
        return 1;
    }
}
}

namespace ultramodern {
void quit() { exited.store(true); frame_step::wake(); frame_step::wake_threads(); }
bool is_game_started() { return true; }
namespace rsp {
void init() {}
bool run_task(RDRAM_ARG const OSTask*) { // the audio microcode writes guest memory (an output buffer); hidden frames must still run it
    ++*reinterpret_cast<std::uint32_t*>(rdram + (audio_runs_word & 0x1FFFFFFFu));
    device.audio_tasks.fetch_add(1);
    return true;
}
}
namespace extensions {
void on_displaylist_submitted(PTR(u64)) {}
void on_displaylist_parsed(PTR(u64)) {}
void on_displaylist_completed(PTR(u64)) {}
}
namespace error_handling {
void message_box(const char*) {}
[[noreturn]] void quick_exit(const char*, int, const char*, int) { std::abort(); }
}
}
extern "C" u32 osVirtualToPhysical(PTR(void) address) { return static_cast<u32>(address) & 0x1FFFFFFFu; }

void run_thread_function(std::uint8_t* rdram, std::uint64_t entrypoint, std::uint64_t, std::uint64_t) {
    try {
        if (entrypoint == 1) idle_guest(rdram);
        else if (entrypoint == 2) main_guest(rdram);
        else if (entrypoint == 3) display_guest(rdram);
        else throw std::runtime_error("unknown fixture guest entrypoint");
    } catch (const ultramodern::thread_terminated&) { throw; }
    catch (const std::exception& error) {
        std::cerr << "fixture guest: " << error.what() << '\n';
        guest_failed.store(true);
        ultramodern::quit();
        throw ultramodern::thread_terminated{};
    }
}

namespace {
struct Capture { int code = -1; std::string output; };
Capture run_child(const std::string& self, const std::string& mode, const std::string& file) {
    Capture result;
    const std::string command = "\"" + self + "\" --hidden-run " + mode + " \"" + file + "\" 2>&1";
    FILE* pipe = popen(command.c_str(), "r");
    require(pipe != nullptr, "cannot start the child");
    char buffer[512];
    while (std::fgets(buffer, sizeof buffer, pipe)) result.output += buffer;
    const int status = pclose(pipe);
    result.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return result;
}
std::vector<std::string> lines_of(const std::string& file, const std::string& prefix) {
    std::ifstream in(file);
    std::vector<std::string> result;
    for (std::string line; std::getline(in, line);) if (line.rfind(prefix, 0) == 0) result.push_back(line);
    return result;
}
int parent(const std::string& self) {
    const auto directory = std::filesystem::temp_directory_path() / ("sk2-hidden-frames-" + std::to_string(::getpid()));
    std::filesystem::create_directories(directory);
    int failures = 0;
    const auto run = [&](const std::string& mode) {
        const auto file = (directory / (mode + ".txt")).string();
        const auto outcome = run_child(self, mode, file);
        if (outcome.code != 0) { std::cerr << "child " << mode << " failed (" << outcome.code << "):\n" << outcome.output; ++failures; }
        return file;
    };
    const auto visible = run("visible"), hidden = run("hidden"), anyway = run("anyway"), tripwire = run("tripwire");
    if (!failures) {
        const auto sim_visible = lines_of(visible, "sim "), sim_hidden = lines_of(hidden, "sim "), sim_anyway = lines_of(anyway, "sim ");
        require(!sim_visible.empty() && sim_visible.size() == sim_hidden.size(), "no simulation records");
        for (std::size_t index = 0; index < sim_visible.size(); ++index) {
            require(sim_visible[index] == sim_hidden[index],
                    "hidden run differs from the visible run:\n  " + sim_visible[index] + "\n  " + sim_hidden[index]);
            require(sim_visible[index] == sim_anyway[index], "rendered-anyway run differs from the visible run");
        }
        require(lines_of(tripwire, "tripwire ok").size() == 1, "tripwire child did not complete");
        // The device sides differ exactly where hidden frames were requested (the visible run draws everything).
        const auto dev_visible = lines_of(visible, "dev "), dev_hidden = lines_of(hidden, "dev ");
        require(dev_visible.size() == dev_hidden.size() && dev_visible != dev_hidden, "hidden run's device records equal the visible run's");
    }
    std::filesystem::remove_all(directory);
    if (!failures) std::cout << "hidden-frames tests passed\n";
    return failures ? 1 : 0;
}
}

int main(int argc, char** argv) {
    try {
        const std::string mode = argc > 1 ? argv[1] : "";
        if (mode == "--hidden-frames") return parent(argv[0]);
        if (mode == "--hidden-run" && argc == 4) return child(argv[2], argv[3]);
        std::cerr << "usage: hidden_frames --hidden-frames | --hidden-run visible|hidden|anyway|tripwire FILE\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "hidden frames test: " << error.what() << '\n';
        return 1;
    }
}
