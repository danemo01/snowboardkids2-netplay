#pragma once

// A recorder of slow calls: which call that leaves our code took long, on which thread, when.
//
// A session's tick log says how long a tick worked and how long its device read, its audio call and its renderer calls
// took. A real session had a frame of 2.17 seconds in which all the timers the log had were zero: nothing named the call
// that waited. This is the tool for that: a scoped timer around every call into the host (the device layer, the audio
// device, the window system, sockets, files, the UI) on the threads a frame depends on. A call that takes 20 ms or more
// leaves an entry (name, duration, thread, wall clock) in a small ring; the session's tick log prints the entries since
// its previous line as `slow`, and the status file counts them. A call that never returns is not recorded (nothing is
// recorded before the scope ends): the long tick and the missing `slow` entry then say "inside the frame itself".
//
// Cost when nothing is slow: two reads of the steady clock per scope. Header-only; safe from any thread.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace sk2::slow_calls {

constexpr std::uint64_t threshold_ns = 20'000'000; // a call at least this long is recorded
constexpr std::size_t ring_size = 32;

struct Entry {
    const char* name = "";   // a string literal
    const char* thread = ""; // the label of the thread that made the call (name_thread), "?" when it has none
    std::uint64_t ns = 0;
    std::uint64_t wall_ms = 0; // when the call returned (milliseconds since 1970 UTC)
};

namespace detail {
struct State {
    std::mutex lock;
    std::array<Entry, ring_size> ring{};
    std::uint64_t recorded = 0; // entries ever written
    std::uint64_t taken = 0;    // entries handed out by take()
};
inline State& state() {
    static State instance;
    return instance;
}
inline const char*& label() {
    thread_local const char* text = "?";
    return text;
}
inline std::uint64_t steady_ns() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace detail

// Names the calling thread in the entries it leaves ("tick", "main", ...). A string literal.
inline void name_thread(const char* text) noexcept { detail::label() = text; }

// Records a call of `ns` nanoseconds when that is the threshold or more. `thread`: nullptr for the calling thread's label.
inline void note(const char* name, std::uint64_t ns, const char* thread = nullptr) noexcept {
    if (ns < threshold_ns) return;
    Entry entry;
    entry.name = name;
    entry.thread = thread != nullptr ? thread : detail::label();
    entry.ns = ns;
    entry.wall_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    auto& s = detail::state();
    std::lock_guard<std::mutex> guard(s.lock);
    s.ring[s.recorded % ring_size] = entry;
    ++s.recorded;
}

// The entries recorded since the last take, oldest first, at most `capacity` (and at most what the ring still holds: older
// ones are lost and only counted). Returns how many were written to `out`.
inline std::size_t take(Entry* out, std::size_t capacity) noexcept {
    auto& s = detail::state();
    std::lock_guard<std::mutex> guard(s.lock);
    if (s.recorded - s.taken > ring_size) s.taken = s.recorded - ring_size;
    std::size_t count = 0;
    for (; s.taken < s.recorded && count < capacity; ++s.taken, ++count) out[count] = s.ring[s.taken % ring_size];
    return count;
}

// Slow calls recorded so far.
inline std::uint64_t recorded() noexcept {
    auto& s = detail::state();
    std::lock_guard<std::mutex> guard(s.lock);
    return s.recorded;
}

// Times the scope it lives in.
class Scope {
public:
    explicit Scope(const char* name) noexcept : name_(name), start_(detail::steady_ns()) {}
    ~Scope() { note(name_, detail::steady_ns() - start_); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    const char* name_;
    std::uint64_t start_;
};

} // namespace sk2::slow_calls
