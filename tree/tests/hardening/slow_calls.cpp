// The slow-call recorder (include/sk2_slow_calls.hpp): a call into the host that takes 20 ms or more leaves its name, its
// duration, its thread and the wall clock; a quick call leaves nothing; the session's log takes the entries once, oldest
// first; the ring is bounded.
#include "sk2_slow_calls.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
using namespace sk2::slow_calls;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
std::uint64_t wall_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

void test_scopes() {
    Entry entries[8];
    require(take(entries, 8) == 0 && recorded() == 0, "something was recorded before any call");
    {
        Scope quick("quick_call");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    require(take(entries, 8) == 0 && recorded() == 0, "a call of 2 ms was recorded");
    name_thread("tick");
    const std::uint64_t before = wall_ms();
    {
        Scope slow("device_read");
        std::this_thread::sleep_for(std::chrono::milliseconds(35));
    }
    std::thread other([] { // another thread, without a label
        Scope slow("present");
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    });
    other.join();
    const std::uint64_t after = wall_ms();
    require(recorded() == 2 && take(entries, 8) == 2, "two slow calls were not recorded as two");
    require(std::strcmp(entries[0].name, "device_read") == 0 && std::strcmp(entries[0].thread, "tick") == 0 && entries[0].ns >= 35'000'000 &&
                entries[0].ns < 2'000'000'000 && entries[0].wall_ms >= before && entries[0].wall_ms <= after,
            "the first entry is not the 35 ms device read of the tick thread");
    require(std::strcmp(entries[1].name, "present") == 0 && std::strcmp(entries[1].thread, "?") == 0 && entries[1].ns >= 25'000'000 && entries[1].wall_ms >= entries[0].wall_ms,
            "the second entry is not the 25 ms call of the unnamed thread");
    require(take(entries, 8) == 0 && recorded() == 2, "an entry was handed out twice");
    std::printf("slow calls: %s %llu ms on '%s', %s %llu ms on '%s'; a 2 ms call left nothing\n", entries[0].name, static_cast<unsigned long long>(entries[0].ns / 1'000'000),
                entries[0].thread, entries[1].name, static_cast<unsigned long long>(entries[1].ns / 1'000'000), entries[1].thread);
}

// Durations measured elsewhere (the renderer's, on its own thread) are entered by hand; the threshold is the same.
void test_notes_and_ring() {
    Entry entries[64];
    note("display_list", threshold_ns - 1, "gfx");
    require(take(entries, 64) == 0, "a duration under the threshold was recorded");
    note("display_list", threshold_ns, "gfx");
    require(take(entries, 64) == 1 && std::strcmp(entries[0].thread, "gfx") == 0 && entries[0].ns == threshold_ns, "a noted duration is not recorded as given");
    // More than the ring holds between two takes: the newest are kept, in order, and the count goes on.
    const std::uint64_t base = recorded();
    for (std::uint64_t n = 0; n < ring_size + 10; ++n) note("many", threshold_ns + n, "main");
    require(recorded() == base + ring_size + 10, "the count of slow calls is wrong");
    const std::size_t got = take(entries, 64);
    require(got == ring_size, "the ring handed out " + std::to_string(got) + " entries");
    for (std::size_t index = 0; index < got; ++index)
        require(entries[index].ns == threshold_ns + 10 + index, "the ring lost the order of its entries");
    // A reader that takes a few at a time gets the rest next time.
    for (std::uint64_t n = 0; n < 5; ++n) note("few", threshold_ns + n, "main");
    require(take(entries, 2) == 2 && entries[1].ns == threshold_ns + 1 && take(entries, 64) == 3 && entries[2].ns == threshold_ns + 4, "taking in two parts lost entries");
}
} // namespace

int main() {
    try {
        test_scopes();
        test_notes_and_ring();
    } catch (const std::exception& error) {
        std::cerr << "slow calls test failed: " << error.what() << "\n";
        return 1;
    }
    std::cout << "slow calls tests passed\n";
    return 0;
}
