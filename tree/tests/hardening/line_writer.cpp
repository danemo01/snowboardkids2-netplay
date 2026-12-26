// The session log's writer thread (include/sk2_line_writer.hpp).
//
// What it is for: the tick thread hands a finished log line over and never waits for the file. Shown here with a sink
// (the "file") that blocks for half a second: the producer's hand-overs take no time while it blocks, every line arrives
// in order once it lets go, and a close writes what is queued before it returns. The queue is bounded: with a sink that
// stays blocked, the lines that do not fit are dropped and counted, never waited for.
#include "sk2_line_writer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
double ms_since(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }
std::string line_of(unsigned number) { return "{\"t\":" + std::to_string(number) + "}\n"; }

// Splits what the sink was given back into lines.
std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t from = 0;
    for (std::size_t at; (at = text.find('\n', from)) != std::string::npos; from = at + 1) lines.push_back(text.substr(from, at - from + 1));
    if (from != text.size()) lines.push_back(text.substr(from)); // an unfinished line: a failure of the writer
    return lines;
}

// A file that takes half a second for its first write: the ticks go on.
void test_a_blocked_sink_does_not_delay_the_producer() {
    std::string file;
    std::atomic<unsigned> writes{0};
    constexpr unsigned ticks = 2000;
    double longest_ms = 0, total_ms = 0, blocked_ms = 0;
    {
        sk2::LineWriter writer([&](const std::string& lines) {
            if (writes.fetch_add(1) == 0) {
                const auto start = Clock::now();
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                blocked_ms = ms_since(start);
            }
            file += lines;
        });
        require(writer.line(line_of(0)), "the first line was refused");
        while (writes.load() == 0) std::this_thread::yield(); // the sink has the first line and blocks now
        const auto begin = Clock::now();
        for (unsigned tick = 1; tick < ticks; ++tick) {
            const auto start = Clock::now();
            require(writer.line(line_of(tick)), "line " + std::to_string(tick) + " was refused while the sink was blocked");
            longest_ms = std::max(longest_ms, ms_since(start));
        }
        total_ms = ms_since(begin);
        // Every hand-over together took a fraction of the time the sink was blocked (it blocks for 500 ms; a producer that
        // waited for it even once would have needed that long).
        require(total_ms < 250.0, "handing " + std::to_string(ticks) + " lines over took " + std::to_string(total_ms) + " ms while the sink blocked for 500 ms");
        require(writer.written() <= 1 && writer.dropped() == 0, "lines were written or dropped while the sink was blocked");
        const auto closing = Clock::now();
        writer.close(line_of(ticks));
        // close() waited for the sink: everything is in the file when it returns.
        require(blocked_ms >= 450.0 && ms_since(closing) + total_ms >= 200.0, "the sink did not block as the test intends");
        require(writer.written() == ticks + 1 && writer.dropped() == 0 && writer.queued_max() >= ticks / 2, "the writer's counters are wrong");
        require(!writer.line(line_of(9999)), "a closed writer took a line");
        writer.close(line_of(8888)); // again: nothing happens
    }
    const auto lines = lines_of(file);
    require(lines.size() == ticks + 1, "the file has " + std::to_string(lines.size()) + " lines of " + std::to_string(ticks + 1));
    for (unsigned number = 0; number <= ticks; ++number)
        require(lines[number] == line_of(number), "line " + std::to_string(number) + " of the file is '" + lines[number] + "'");
    std::printf("line writer: %u lines handed over in %.2f ms in total (longest %.3f ms) while the sink was blocked for %.0f ms; all written at the close, in order\n",
                ticks - 1, total_ms, longest_ms, blocked_ms);
}

// A file that never comes back while the session runs: the queue is bounded, the rest is dropped and counted, and the
// producer still does not wait. What was queued is written when the sink lets go; the closing line is written in any case.
void test_the_queue_is_bounded() {
    std::string file;
    std::atomic<bool> release{false};
    std::atomic<unsigned> writes{0};
    constexpr unsigned capacity = 100, ticks = 1000;
    sk2::LineWriter writer([&](const std::string& lines) {
        if (writes.fetch_add(1) == 0)
            while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        file += lines;
    }, capacity);
    require(writer.line(line_of(0)), "the first line was refused");
    while (writes.load() == 0) std::this_thread::yield();
    unsigned taken = 0;
    const auto begin = Clock::now();
    for (unsigned tick = 1; tick <= ticks; ++tick) taken += writer.line(line_of(tick)) ? 1 : 0;
    const double total_ms = ms_since(begin);
    require(taken == capacity && writer.dropped() == ticks - capacity && total_ms < 250.0,
            "a full queue took " + std::to_string(taken) + " lines and dropped " + std::to_string(writer.dropped()) + " in " + std::to_string(total_ms) + " ms");
    release.store(true);
    writer.close("{\"type\":\"end\"}\n");
    const auto lines = lines_of(file);
    require(lines.size() == capacity + 2 && lines.front() == line_of(0) && lines.back() == "{\"type\":\"end\"}\n", "the file after a full queue has " +
            std::to_string(lines.size()) + " lines");
    for (unsigned number = 1; number <= capacity; ++number) require(lines[number] == line_of(number), "the queue changed the order of what it kept");
    std::printf("line writer: a queue of %u kept %u of %u lines while the sink was blocked, dropped and counted %llu, and wrote the closing line\n", capacity, taken,
                ticks, static_cast<unsigned long long>(writer.dropped()));
}

// Nothing to write, and a writer that is only destroyed.
void test_idle_and_destruction() {
    unsigned calls = 0;
    {
        sk2::LineWriter writer([&](const std::string&) { ++calls; });
        writer.close();
        require(writer.written() == 0 && writer.dropped() == 0, "an idle writer counted something");
    }
    require(calls == 0, "an idle writer called its sink");
    std::string file;
    {
        sk2::LineWriter writer([&](const std::string& lines) { file += lines; });
        for (unsigned number = 0; number < 50; ++number) writer.line(line_of(number));
    } // the destructor is a close: nothing is lost
    require(lines_of(file).size() == 50, "a destroyed writer lost lines");
}
} // namespace

int main() {
    try {
        test_a_blocked_sink_does_not_delay_the_producer();
        test_the_queue_is_bounded();
        test_idle_and_destruction();
    } catch (const std::exception& error) {
        std::cerr << "line writer test failed: " << error.what() << "\n";
        return 1;
    }
    std::cout << "line writer tests passed\n";
    return 0;
}
