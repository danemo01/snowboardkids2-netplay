#include "sk2_scheduler_timeline.hpp"
#include "ultramodern/scheduler_observer.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace sk2::determinism {
namespace {
struct Capture {
    std::unique_ptr<ultramodern::SchedulerEvent[]> events;
    std::atomic<std::uint64_t> reservations{0};
    std::FILE* file = nullptr;
    std::filesystem::path path;
    std::uint64_t last_frame = 2, next_frame = 0;
    bool input_started = false;
    std::atomic<bool> window_closed{false};
} capture;

void observe(void*, const ultramodern::SchedulerEvent& event) noexcept {
    // Each reservation owns a distinct immutable slot. The consumer waits for
    // admission to close and all admitted callbacks to finish; reservation
    // itself is not publication.
    const auto index = capture.reservations.fetch_add(1, std::memory_order_relaxed);
    if (index < scheduler_timeline_capacity) capture.events[index] = event;
}
void number(std::string& text, std::string_view key, auto value) {
    text += ",\"";
    text += key;
    text += "\":";
    char buffer[32];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    text.append(buffer, result.ptr);
}
void boolean(std::string& text, std::string_view key, bool value) {
    text += ",\""; text += key; text += value ? "\":true" : "\":false";
}
void quoted(std::string& text, std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    text += '"';
    for (const unsigned char byte : value) {
        if (byte == '"' || byte == '\\') { text += '\\'; text += byte; }
        else if (byte < 32) { text += "\\u00"; text += hex[byte >> 4]; text += hex[byte & 15]; }
        else text += byte;
    }
    text += '"';
}
bool output(std::string_view text) noexcept {
    return std::fwrite(text.data(), 1, text.size(), capture.file) == text.size() && !std::ferror(capture.file);
}
constexpr const char* kinds[] = {
    "enqueue_begin", "enqueue_end", "drain_begin", "drain_end", "queue_send", "queue_send_fail",
    "queue_receive", "queue_receive_fail", "block_send", "block_recv", "runnable", "baton",
    "task_submit", "task_begin", "task_end", "input_prepare", "input_end"
};
constexpr const char* apis[] = {"none", "send", "jam", "recv"};
constexpr const char* phases[] = {"boot", "pre_input", "post_input"};
std::string event_text(const ultramodern::SchedulerEvent& event, std::uint64_t sequence) {
    std::string text = "{\"type\":\"timeline\"";
    text.reserve(1400);
    number(text, "seq", sequence);
    number(text, "monotonic_ns", event.monotonic_ns);
    text += ",\"kind\":\""; text += kinds[static_cast<unsigned>(event.kind)];
    text += "\",\"lane\":\"";
    text += event.executing.role == ultramodern::MessageProducerRole::guest ? "guest" : "native";
    text += "\",\"phase\":\""; text += phases[event.phase]; text += '"';
    number(text, "frame", event.frame);
    boolean(text, "input_started", event.input_started);
    number(text, "baton_epoch", event.baton_epoch);
    number(text, "drain_epoch", event.drain_epoch);
    number(text, "role", static_cast<unsigned>(event.executing.role));
    number(text, "thread", event.executing.thread);
    number(text, "generation", event.executing.generation);
    number(text, "os_call", event.execution.os_call);
    text += ",\"api\":\""; text += apis[static_cast<unsigned>(event.execution.api)]; text += '"';
    number(text, "requested_queue", event.execution.requested_queue);
    number(text, "callsite_pc", event.execution.callsite_pc);
    number(text, "source", static_cast<unsigned>(event.origin.source));
    number(text, "producer_role", static_cast<unsigned>(event.origin.producer.role));
    number(text, "producer_thread", event.origin.producer.thread);
    number(text, "producer_generation", event.origin.producer.generation);
    number(text, "request", event.origin.request);
    number(text, "correlation", event.origin.correlation);
    number(text, "attempt", event.origin.attempt);
    number(text, "enqueued_generation", event.origin.enqueued_generation);
    number(text, "queue", event.queue);
    number(text, "queue_generation", event.queue_generation);
    number(text, "message", event.message);
    boolean(text, "jam", event.jam);
    boolean(text, "requeue", event.requeue);
    number(text, "occupancy_before", event.occupancy_before);
    number(text, "occupancy_after", event.occupancy_after);
    number(text, "capacity", event.capacity);
    number(text, "peer_thread", event.peer.thread);
    number(text, "peer_generation", event.peer.generation);
    number(text, "count", event.count);
    number(text, "task_id", event.task.id);
    number(text, "task_address", event.task.address);
    number(text, "task_type", event.task.type);
    number(text, "task_data", event.task.data);
    text += "}\n";
    return text;
}
} // namespace

bool start_scheduler_timeline(const std::filesystem::path& path, std::uint64_t last_frame,
                              std::string_view determinism_log) {
    if (capture.file || last_frame > scheduler_last_frame_max)
        throw std::runtime_error("scheduler timeline already active or last frame out of range");
    auto events = std::make_unique<ultramodern::SchedulerEvent[]>(scheduler_timeline_capacity);
    capture.path = path;
#ifdef _WIN32
    capture.file = _wfopen(path.c_str(), L"wbx");
#else
    capture.file = std::fopen(path.c_str(), "wbx");
#endif
    if (!capture.file) { std::perror("SK2 scheduler: exclusive output creation failed"); return false; }
    try {
        std::string header = "{\"type\":\"header\",\"format\":\"sk2-scheduler\",\"version\":1";
        number(header, "capacity", scheduler_timeline_capacity);
        number(header, "last_frame", last_frame);
        header += ",\"determinism_log\":"; quoted(header, determinism_log);
        header += ",\"clock\":\"steady_clock nanoseconds since observer installation; runtime-local, not cross-run identity\","
                  "\"scope\":\"observer installation through inclusive input frame; no reconstructed history\","
                  "\"ordering\":\"seq is reservation order, not publication; enqueue brackets are not atomic publication; native input/baton/drain are independent snapshots\","
                  "\"input_anchor\":\"one atomic token: boot=0, otherwise ((frame+1)<<2)|phase; phase 1 pre_input, 2 post_input\"}\n";
        if (!output(header) || std::fflush(capture.file) != 0)
            throw std::runtime_error("cannot write scheduler timeline header");
    } catch (...) {
        std::fclose(capture.file);
        capture.file = nullptr;
        throw;
    }
    capture.events = std::move(events);
    capture.reservations.store(0, std::memory_order_relaxed);
    capture.last_frame = last_frame;
    capture.next_frame = 0;
    capture.input_started = capture.window_closed = false;
    ultramodern::set_scheduler_observer(observe, nullptr);
    return true;
}

void scheduler_input_prepare() noexcept {
    if (!ultramodern::scheduler_observer_enabled()) return;
    if (capture.next_frame > capture.last_frame) {
        capture.window_closed = true;
        ultramodern::close_scheduler_window();
        return;
    }
    capture.input_started = true;
    ultramodern::scheduler_input_anchor(capture.next_frame++, false);
    ultramodern::emit_scheduler_event({ultramodern::SchedulerEventKind::input_prepare});
}
void scheduler_input_end() noexcept {
    if (!ultramodern::scheduler_observer_enabled() || !capture.input_started) return;
    ultramodern::scheduler_input_anchor(capture.next_frame - 1, true);
    ultramodern::emit_scheduler_event({ultramodern::SchedulerEventKind::input_end});
}

bool stop_scheduler_timeline(bool identity_overflow) noexcept {
    if (!capture.file) return true;
    ultramodern::set_scheduler_observer(nullptr, nullptr);
    const auto reservations = capture.reservations.load(std::memory_order_relaxed);
    const auto records = std::min<std::uint64_t>(reservations, scheduler_timeline_capacity);
    const auto overflow = reservations - records;
    bool ok = true;
    int recovery = -1;
    std::int64_t footer_offset = -1;
    try {
        for (std::uint64_t index = 0; index < records; ++index) {
            if (!output(event_text(capture.events[index], index))) { ok = false; break; }
        }
        if (std::fflush(capture.file) != 0) ok = false;
#ifdef _WIN32
        footer_offset = _ftelli64(capture.file);
        recovery = _dup(_fileno(capture.file));
#else
        footer_offset = ftello(capture.file);
        recovery = dup(fileno(capture.file));
#endif
        if (footer_offset < 0 || recovery < 0) ok = false;
        std::string footer = "{\"type\":\"end\"";
        number(footer, "records", records);
        number(footer, "overflow", overflow);
        boolean(footer, "identity_overflow", identity_overflow);
        boolean(footer, "window_closed", capture.window_closed);
        boolean(footer, "complete", ok && overflow == 0 && !identity_overflow);
        footer += ",\"reason\":\"";
        footer += !ok ? "io_error" : overflow ? "overflow" : identity_overflow ? "identity_overflow" :
            capture.window_closed ? "frame_limit" : "game_stop";
        footer += "\"}\n";
        if (!output(footer)) ok = false;
    } catch (...) { ok = false; }
    if (std::fflush(capture.file) != 0) ok = false;
    if (std::fclose(capture.file) != 0) ok = false;
    // Revoke a success footer after any write/flush/close failure. An absent
    // footer is unambiguously incomplete, even if the disk cannot accept more.
    if (!ok) {
        bool revoked = false;
        if (recovery >= 0 && footer_offset >= 0) {
#ifdef _WIN32
            revoked = _chsize_s(recovery, static_cast<std::uint64_t>(footer_offset)) == 0;
#else
            revoked = ftruncate(recovery, static_cast<off_t>(footer_offset)) == 0;
#endif
        }
        if (!revoked) {
            std::error_code error;
            std::filesystem::remove(capture.path, error);
            if (error) std::fputs("SK2 scheduler: could not revoke invalid output footer\n", stderr);
        }
    }
    if (recovery >= 0) {
        // This duplicate carries no buffered capture data; closing the actual
        // output above determines capture success, not auxiliary cleanup.
#ifdef _WIN32
        (void)_close(recovery);
#else
        (void)close(recovery);
#endif
    }
    capture.file = nullptr;
    capture.events.reset();
    if (!ok) std::fputs("SK2 scheduler: output write/flush/close failed; timeline is incomplete\n", stderr);
    if (overflow) std::fprintf(stderr, "SK2 scheduler: %llu events exceeded fixed capture capacity; timeline is incomplete\n",
                               static_cast<unsigned long long>(overflow));
    if (identity_overflow) std::fputs("SK2 scheduler: queue/thread identity registry overflow; timeline is incomplete\n", stderr);
    return ok && overflow == 0 && !identity_overflow;
}
} // namespace sk2::determinism
