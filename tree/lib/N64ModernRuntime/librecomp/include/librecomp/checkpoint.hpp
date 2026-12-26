#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// Checkpoint/restore support for librecomp-owned native state (see ultramodern/checkpoint.hpp).
namespace recomp {
// Each registers one domain; call before runtime threads start, after ultramodern::checkpoint::enable().
void register_pi_checkpoint_domain();      // EEPROM/save image (class R, restore refused if it changed)
void register_rsp_checkpoint_domain();     // RSP DMEM (class R)
void register_overlay_checkpoint_domain(); // loaded overlay sections, function map, section address table (class R)
void register_heap_checkpoint_domain();    // heap high-water mark (class R), the end of the heap's extent
inline void register_checkpoint_domains() {
    register_pi_checkpoint_domain();
    register_rsp_checkpoint_domain();
    register_overlay_checkpoint_domain();
    register_heap_checkpoint_domain();
}

// First guest address of the o1heap arena (0x80000000 + heap_offset); meaningful only after init_heap.
std::uint32_t heap_base();
// Exclusive guest address above which the heap has never written (0 before init_heap): the max over every allocation of
// its fragment end plus one fragment header, and at least the instance header plus the root fragment header. The heap
// extent of a checkpoint is [mod_rdram_start, this rounded up to a page). Monotone; restored by the "heap" domain.
std::uint32_t heap_high_water();
// Always-on, cheap (one 4 KiB page and a few counters) proof that the invariant "everything the heap has written lies
// below heap_high_water()" holds: allocator invariants, peak usage against the mark, first-allocation layout, and a
// zero page above the mark. Returns false with `why` when it cannot be established (true before init_heap).
bool heap_extent_check(std::uint8_t* rdram, std::string& why);
}
