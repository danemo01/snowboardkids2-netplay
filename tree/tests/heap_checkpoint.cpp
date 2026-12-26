// The recomp heap's checkpoint bookkeeping (librecomp/src/heap.cpp) against the real o1heap: heap_high_water() must bound
// every byte the allocator and its callers write, heap_extent_check() must notice what it cannot vouch for, and the "heap"
// domain must put the mark back. Only heap.cpp and o1heap.c are linked; the two librecomp/ultramodern entry points the
// heap calls are stubbed below.
#include "librecomp/addresses.hpp"
#include "librecomp/checkpoint.hpp"
#include "librecomp/overlays.hpp"
#include "ultramodern/checkpoint.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace ultramodern::checkpoint {
std::vector<Domain> registered;
void register_domain(const Domain& domain) { registered.push_back(domain); }
} // namespace ultramodern::checkpoint
void recomp::overlays::register_base_export(const std::string&, recomp_func_t*) {}

namespace {
constexpr std::uint32_t ram_base = 0x80000000u;
std::uint8_t* rdram = nullptr;

void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }

std::uint8_t* at(std::uint32_t address) { return rdram + (address - ram_base); }
std::uint32_t address_of(const void* pointer) {
    return ram_base + static_cast<std::uint32_t>(static_cast<const std::uint8_t*>(pointer) - rdram);
}
std::uint32_t page_up(std::uint32_t value) { return (value + 0xFFFu) & ~0xFFFu; }

// Nothing at or above the mark has ever been written: a megabyte of window above it (the allocator only writes within
// 32 bytes of the highest fragment, so the window is far more than needed) is all zero.
void require_nothing_above_mark(const char* where) {
    const std::uint32_t mark = recomp::heap_high_water();
    for (std::uint32_t address = mark; address < mark + 0x100000u; address += 8) {
        std::uint64_t word;
        std::memcpy(&word, at(address), sizeof word);
        if (word != 0) {
            std::cerr << "non-zero heap word at 0x" << std::hex << address << " above mark 0x" << mark << std::dec << '\n';
            throw std::runtime_error(std::string(where) + ": heap bytes above the mark");
        }
    }
}

struct Allocation { std::uint8_t* pointer; std::uint32_t amount; };

void check_everything(const char* where) {
    std::string why;
    if (!recomp::heap_extent_check(rdram, why)) throw std::runtime_error(std::string(where) + ": heap_extent_check refused: " + why);
    require_nothing_above_mark(where);
}

std::uint8_t* fresh_ram() {
    std::free(rdram);
    rdram = static_cast<std::uint8_t*>(std::calloc(1, recomp::mem_size)); // lazily zeroed, like the mmap'd RDRAM
    require(rdram != nullptr, "cannot reserve the RDRAM mapping");
    return rdram;
}
} // namespace

int main() {
    try {
        fresh_ram();
        std::string why;

        // Before init_heap there is no heap: no mark, nothing to refuse.
        require(recomp::heap_high_water() == 0 && recomp::heap_extent_check(rdram, why), "an uninitialised heap has a mark");
        recomp::register_heap_checkpoint_domain();
        require(ultramodern::checkpoint::registered.size() == 1 &&
                std::string(ultramodern::checkpoint::registered[0].name) == "heap", "the heap domain was not registered");
        const auto domain = ultramodern::checkpoint::registered[0];

        // A heap that starts behind some mod sections (not page aligned on purpose).
        const std::uint32_t start = static_cast<std::uint32_t>(recomp::mod_rdram_start) + 0x5230u;
        recomp::init_heap(rdram, start);
        require(recomp::heap_base() == start, "heap_base is not the aligned arena start");
        const std::uint32_t initial = recomp::heap_high_water();
        require(initial > start && initial <= start + 0x100, "the initial mark is not just the instance and the root fragment header");
        check_everything("after init");

        // Churn: random sizes (1 byte .. 300 KB, with a bias to small), frees in random order. Every allocation is filled
        // with non-zero bytes, so what the heap and its callers have written is visible in RDRAM. The first allocation also
        // cross-checks the replica of o1heap's instance layout inside heap.cpp (heap_extent_check refuses otherwise).
        std::mt19937_64 random(0x5EED);
        std::vector<Allocation> live;
        std::uint64_t live_bytes = 0;
        std::uint32_t previous_mark = initial;
        for (unsigned step = 0; step < 3000; ++step) {
            const bool allocate = live.empty() || (random() % 100 < 58 && live_bytes < 6u * 1024 * 1024);
            if (allocate) {
                const std::uint32_t amount = (random() % 4 == 0) ? 1 + static_cast<std::uint32_t>(random() % 300000)
                                                                 : 1 + static_cast<std::uint32_t>(random() % 700);
                auto* memory = static_cast<std::uint8_t*>(recomp::alloc(rdram, amount));
                require(memory != nullptr, "an allocation failed");
                std::memset(memory, 0xA5, amount);
                live.push_back({memory, amount});
                live_bytes += amount;
                require(recomp::heap_high_water() >= address_of(memory) + amount, "the mark is below the end of a fresh allocation");
            } else {
                const auto index = static_cast<std::size_t>(random() % live.size());
                recomp::free(rdram, live[index].pointer);
                live_bytes -= live[index].amount;
                live[index] = live.back();
                live.pop_back();
            }
            const std::uint32_t mark = recomp::heap_high_water();
            require(mark >= previous_mark, "the mark decreased");
            previous_mark = mark;
            if (step % 7 == 0 || step < 200) check_everything("during churn");
        }
        check_everything("after churn");
        std::uint32_t highest_user = start;
        for (const auto& allocation : live) highest_user = std::max(highest_user, address_of(allocation.pointer) + allocation.amount);
        require(recomp::heap_high_water() >= highest_user, "the mark is below a live allocation");

        // A failing allocation (too large, zero) changes nothing.
        const std::uint32_t before_fail = recomp::heap_high_water();
        require(recomp::alloc(rdram, 0) == nullptr && recomp::alloc(rdram, 0x7FFFFFFFu) == nullptr, "a bad allocation succeeded");
        require(recomp::heap_high_water() == before_fail, "a failed allocation moved the mark");
        check_everything("after failed allocations");

        // One big allocation moves the mark past it.
        constexpr std::uint32_t big_size = 3u * 1024 * 1024 + 17;
        auto* big = static_cast<std::uint8_t*>(recomp::alloc(rdram, big_size));
        require(big != nullptr, "the big allocation failed");
        std::memset(big, 0xC3, big_size);
        require(recomp::heap_high_water() >= address_of(big) + big_size, "the mark is below the big allocation");
        check_everything("after the big allocation");

        // Domain round trip. A 48 MiB allocation cannot fit in any hole of a span this size, so it extends the mark; the
        // mark is then put back without the RAM (a restore that forgot the zero-fill would leave this state): the cheap
        // check must refuse, and accept again once the mark is put back up.
        std::vector<std::uint8_t> low_blob, high_blob;
        require(domain.save(rdram, low_blob, why) && !low_blob.empty(), "the heap domain did not save");
        const std::uint32_t low_mark = recomp::heap_high_water();
        constexpr std::uint32_t growth_size = 48u * 1024 * 1024;
        auto* growth = static_cast<std::uint8_t*>(recomp::alloc(rdram, growth_size));
        require(growth != nullptr, "the growth allocation failed");
        growth[0] = growth[growth_size - 1] = 0x77; // sparse: only the first and last page are touched
        const std::uint32_t high_mark = recomp::heap_high_water();
        require(high_mark >= address_of(growth) + growth_size && high_mark > low_mark + growth_size, "the growth did not move the mark");
        require(domain.save(rdram, high_blob, why), "the heap domain did not save the grown mark");
        domain.restore(rdram, low_blob);
        require(recomp::heap_high_water() == low_mark, "the heap domain did not put the mark back");
        require(!recomp::heap_extent_check(rdram, why) && why.find("peak usage") != std::string::npos,
                "a mark below the allocator's peak usage was not refused");
        domain.restore(rdram, high_blob);
        require(recomp::heap_high_water() == high_mark, "the heap domain did not restore the grown mark");
        check_everything("after the mark was put back up");
        recomp::free(rdram, growth);

        // Phase 2, on pristine RAM: a stray byte just above the page-rounded mark is found by the guard page ...
        fresh_ram();
        recomp::init_heap(rdram, start);
        require(recomp::heap_extent_check(rdram, why), "a fresh heap was refused");
        const std::uint32_t guard = page_up(recomp::heap_high_water());
        *at(guard + 5) = 1;
        require(!recomp::heap_extent_check(rdram, why) && why.find("above its high-water mark") != std::string::npos,
                "a byte above the page-rounded mark was not found");
        *at(guard + 5) = 0;
        require(recomp::heap_extent_check(rdram, why), "the guard page stayed refused after the byte was cleared");
        // ... and the last byte below the rounded mark is inside the extent, not a violation.
        *at(guard - 1) = 1;
        require(recomp::heap_extent_check(rdram, why), "a byte inside the rounded extent was refused");
        *at(guard - 1) = 0;

        // A re-initialised heap starts a fresh mark.
        fresh_ram();
        recomp::init_heap(rdram, start + 0x10000u);
        require(recomp::heap_high_water() > start + 0x10000u && recomp::heap_high_water() <= start + 0x10100u,
                "init_heap did not reset the mark");

        std::free(rdram);
        std::cout << "heap checkpoint tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "heap checkpoint test: " << error.what() << '\n';
        return 1;
    }
}
