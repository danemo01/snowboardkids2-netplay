#include "o1heap/o1heap.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <ultramodern/checkpoint.hpp>

#include "librecomp/addresses.hpp"
#include "librecomp/checkpoint.hpp"
#include "librecomp/overlays.hpp"
#include "librecomp/helpers.hpp"

static uint32_t heap_offset;

std::uint32_t recomp::heap_base() { return 0x80000000u + heap_offset; }

// ---- checkpoint bookkeeping: how far the heap has written ----------------------------------------------------------
//
// The checkpoint captures guest RAM in extents, and the heap's extent must end where the heap's writes end. o1heap
// (thirdparty/o1heap/o1heap/o1heap.c) writes exactly:
//   * its instance header at the arena base and, at init, the root fragment header right behind it (o1heap.c:252-299);
//   * on an allocation, the allocated fragment's header and, when the chosen free fragment is larger than the request, the
//     header of the leftover fragment at `fragment + fragment_size` (o1heap.c:345-358: new_frag, at most
//     sizeof(Fragment) <= FRAGMENT_SIZE_MIN = 32 bytes, o1heap.c:139), plus the neighbouring fragment's link fields;
//   * on a free, only fragment headers and bin links of fragments that already exist (o1heap.c:391-459);
// and the caller writes the user bytes of a live allocation, which end inside the fragment (fragment_size >= amount + 16,
// o1heap.c:316). Fragments tile the arena from its start, so every header of an existing fragment lies below the highest
// leftover header ever created. Hence `heap_high_water` = max over all allocations of
// (fragment start + fragment_size + FRAGMENT_SIZE_MIN), and at least instance header + root fragment header, bounds
// every byte the heap has ever written (and any byte a well-behaved mod has written into its allocations). The bound is
// monotone; the checkpoint restores it with the rest of the state so that the extent of a restored branch is the
// extent of the checkpoint.
namespace {
constexpr std::uint32_t alignment = O1HEAP_ALIGNMENT;                // o1heap.h:34
constexpr std::uint32_t fragment_size_min = alignment * 2U;          // o1heap.c:98
// o1heap.c:141-148 struct O1HeapInstance (NUM_BINS_MAX bins of 32 bits, o1heap.c:107), padded as INSTANCE_SIZE_PADDED
// (o1heap.c:151). The first allocation cross-checks this replica against the real arena start.
struct InstanceLayout {
    std::uint32_t bins[sizeof(std::uint32_t) * CHAR_BIT];
    std::uint32_t nonempty_bin_mask;
    O1HeapDiagnostics diagnostics;
};
constexpr std::uint32_t instance_size = (sizeof(InstanceLayout) + alignment - 1U) & ~(alignment - 1U);

std::atomic<std::uint32_t> high_water_mark{0}; // guest address, exclusive; 0 until init_heap
std::atomic<bool> heap_layout_ok{true};
std::atomic<bool> first_allocation_seen{false};

constexpr std::uint64_t ram_end = 0x80000000ull + recomp::mem_size;

void raise_high_water(std::uint64_t end) noexcept {
    end = std::min(end, ram_end);
    auto seen = high_water_mark.load(std::memory_order_relaxed);
    while (seen < end && !high_water_mark.compare_exchange_weak(seen, static_cast<std::uint32_t>(end), std::memory_order_relaxed)) {}
}

// o1heap.c:316 roundUpToPowerOf2(amount + O1HEAP_ALIGNMENT); amount >= 1 so the argument is >= 17.
std::uint64_t fragment_size_for(std::uint32_t amount) noexcept {
    const std::uint64_t needed = std::uint64_t(amount) + alignment;
    std::uint64_t size = fragment_size_min;
    while (size < needed) size <<= 1;
    return size;
}

void note_allocation(const uint8_t* rdram, const void* mem, std::uint32_t amount) noexcept {
    const std::uint64_t guest = 0x80000000ull + static_cast<std::uint64_t>(static_cast<const uint8_t*>(mem) - rdram);
    const std::uint64_t fragment = guest - alignment; // o1heap.c:374: the user pointer is fragment + O1HEAP_ALIGNMENT
    // The root fragment is the only free fragment at the first allocation and is split from its front.
    if (!first_allocation_seen.exchange(true) && fragment != std::uint64_t(recomp::heap_base()) + instance_size)
        heap_layout_ok.store(false);
    raise_high_water(fragment + fragment_size_for(amount) + fragment_size_min);
}

// Checkpoint domain (class R): the high-water mark. The allocator's own state is in guest RAM (inside the extent).
bool heap_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) {
    ultramodern::checkpoint::BlobWriter writer(blob);
    writer.put(high_water_mark.load(std::memory_order_relaxed));
    writer.put(static_cast<std::uint8_t>(heap_layout_ok.load()));
    writer.put(static_cast<std::uint8_t>(first_allocation_seen.load()));
    return true;
}
void heap_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    ultramodern::checkpoint::BlobReader reader(blob);
    std::uint32_t top = 0;
    std::uint8_t layout = 0, seen = 0;
    if (!reader.get(top) || !reader.get(layout) || !reader.get(seen)) return;
    high_water_mark.store(top, std::memory_order_relaxed);
    heap_layout_ok.store(layout != 0);
    first_allocation_seen.store(seen != 0);
}
} // namespace

std::uint32_t recomp::heap_high_water() { return high_water_mark.load(std::memory_order_relaxed); }

bool recomp::heap_extent_check(uint8_t* rdram, std::string& why) {
    const std::uint32_t top = high_water_mark.load(std::memory_order_relaxed);
    if (top == 0) return true; // init_heap has not run: there is no heap and no heap extent
    if (!heap_layout_ok.load()) {
        why = "the first allocation was not at the allocator's arena start (o1heap layout assumption violated)";
        return false;
    }
    const auto* heap = reinterpret_cast<const O1HeapInstance*>(&rdram[heap_offset]);
    if (!o1heapDoInvariantsHold(heap)) {
        why = "the allocator's invariants do not hold";
        return false;
    }
    // Used fragments are disjoint and tile the arena from its start, so their peak total cannot exceed the tracked span.
    const O1HeapDiagnostics diagnostics = o1heapGetDiagnostics(heap);
    if (std::uint64_t(diagnostics.peak_allocated) + instance_size > std::uint64_t(top) - heap_base()) {
        why = "the allocator's peak usage exceeds the tracked high-water mark";
        return false;
    }
    // Nothing above the page-rounded mark has ever been written: one page of it is zero.
    const std::uint64_t guard = (std::uint64_t(top) + 0xFFFull) & ~0xFFFull;
    const std::uint64_t guard_end = std::min<std::uint64_t>(guard + 0x1000ull, ram_end);
    for (std::uint64_t at = guard; at + sizeof(std::uint64_t) <= guard_end; at += sizeof(std::uint64_t)) {
        std::uint64_t word;
        std::memcpy(&word, &rdram[at - 0x80000000ull], sizeof word);
        if (word != 0) {
            char text[96];
            std::snprintf(text, sizeof text, "heap data found above its high-water mark (at 0x%08llX)",
                static_cast<unsigned long long>(at));
            why = text;
            return false;
        }
    }
    return true;
}

void recomp::register_heap_checkpoint_domain() {
    ultramodern::checkpoint::register_domain({"heap", heap_save, heap_restore, nullptr});
}

static inline O1HeapInstance* get_heap(uint8_t* rdram) {
    return reinterpret_cast<O1HeapInstance*>(&rdram[heap_offset]);
}

extern "C" void recomp_alloc(uint8_t* rdram, recomp_context* ctx) {
    uint32_t offset = reinterpret_cast<uint8_t*>(recomp::alloc(rdram, ctx->r4)) - rdram;
    ctx->r2 = offset + 0xFFFFFFFF80000000ULL;
}

extern "C" void recomp_free(uint8_t* rdram, recomp_context* ctx) {
    PTR(void) to_free = _arg<0, PTR(void)>(rdram, ctx);
    // Handle NULL frees.
    if (to_free == NULLPTR) {
        return;
    }
    recomp::free(rdram, TO_PTR(void, to_free));
}

void recomp::register_heap_exports() {
    recomp::overlays::register_base_export("recomp_alloc", recomp_alloc);
    recomp::overlays::register_base_export("recomp_free", recomp_free);
}

void recomp::init_heap(uint8_t* rdram, uint32_t address) {
    // Align the heap start to 16 bytes.
    address = (address + 15U) & ~15U;

    // Calculate the offset of the heap from the start of rdram and the size of the heap.
    heap_offset = address - 0x80000000U;
    size_t heap_size = recomp::mem_size - heap_offset;

    printf("Initializing recomp heap at offset 0x%08X with size 0x%08X\n", heap_offset, static_cast<uint32_t>(heap_size));

    o1heapInit(&rdram[heap_offset], heap_size);

    // o1heapInit wrote the instance header and the root fragment header right behind it.
    heap_layout_ok.store(true);
    first_allocation_seen.store(false);
    high_water_mark.store(0, std::memory_order_relaxed);
    raise_high_water(std::uint64_t(address) + instance_size + fragment_size_min);
}

void* recomp::alloc(uint8_t* rdram, size_t size) {
    const auto amount = static_cast<uint32_t>(size); // o1heapAllocate takes a 32-bit amount
    void* mem = o1heapAllocate(get_heap(rdram), amount);
    if (mem != nullptr) note_allocation(rdram, mem, amount);
    return mem;
}

void recomp::free(uint8_t* rdram, void* mem) {
    o1heapFree(get_heap(rdram), mem);
}
