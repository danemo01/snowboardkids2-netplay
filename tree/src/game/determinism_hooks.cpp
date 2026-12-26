#include "sk2_determinism_hooks.h"
#include "sk2_determinism.hpp"

#include <cstdint>

namespace {
namespace det = sk2::determinism;

struct Bindings {
#define BINDING(name) std::uint32_t name = 0;
    SK2_DET_EVENT_CONTEXT_FIELDS(BINDING)
#undef BINDING
};
Bindings bindings;
bool bound = false;

/* allocateMemoryNode is a leaf with no guest scheduling points. Its original
 * flag pointer is otherwise overwritten on the new-allocation paths. TLS keeps
 * separate guest host threads from sharing this small entry/return scratch. */
struct Allocation {
    std::uint32_t asset = 0;
    std::uint32_t flag = 0;
};
thread_local Allocation allocation;

class Guest {
public:
    explicit Guest(std::uint8_t* memory) : rdram(memory) {}
    bool valid = true;

    static bool contains(std::uint32_t address, std::uint32_t bytes, unsigned alignment = 4) {
        return (address & (alignment - 1)) == 0 && address >= 0x80000000 &&
               address <= 0x81000000 - bytes;
    }
    std::uint32_t word(std::uint32_t address) {
        if (!contains(address, 4)) { valid = false; return 0; }
        return static_cast<std::uint32_t>(MEM_W(0, extend(address)));
    }
    std::uint32_t half(std::uint32_t address) {
        if (!contains(address, 2, 2)) { valid = false; return 0; }
        return MEM_HU(0, extend(address));
    }
    std::uint32_t byte(std::uint32_t address) {
        if (!contains(address, 1, 1)) { valid = false; return 0; }
        return MEM_BU(0, extend(address));
    }

private:
    std::uint8_t* rdram;
    static gpr extend(std::uint32_t address) {
        return static_cast<gpr>(static_cast<std::int64_t>(static_cast<std::int32_t>(address)));
    }
};

void publish(Guest& guest, det::Event& event) {
    if (!guest.valid) event.kind = 0; // Recorder fails closed, never changes the game.
    det::record_event(event);
}

void task_context(Guest& guest, det::Event& event, std::uint32_t task) {
    event.task = task;
    if (task == 0) return;
    if (!Guest::contains(task, 0x28)) { guest.valid = false; return; }
    event.callback = guest.word(task + 0x20);
    event.old_callback = event.new_callback = event.callback;
    event.old_state = event.new_state = guest.byte(task + 0x0e);
}

det::Event context(Guest& guest, unsigned kind, bool on_game_task = true) {
    det::Event event;
    event.kind = kind;
    event.global_tick = guest.half(bindings.global_tick); // gGlobalFrameCounter is u16.
    event.frame = guest.word(bindings.frame);
    event.completed_frame = guest.word(bindings.completed_frame);
    event.rng_a = guest.word(bindings.rng_a);
    event.rng_b = guest.word(bindings.rng_b);
    if (on_game_task) {
        event.scheduler = guest.word(bindings.scheduler);
        if (event.scheduler != 0) {
            if (!Guest::contains(event.scheduler, 0x50)) guest.valid = false;
            else event.scheduler_state = guest.byte(event.scheduler + 0x18);
        }
        task_context(guest, event, guest.word(bindings.task));
    }
    return event;
}

void asset_context(Guest& guest, det::Event& event, std::uint32_t buffer, bool sequence_valid = true) {
    event.buffer = buffer;
    if (buffer == 0) return;
    if (buffer < 0x80000020 || !Guest::contains(buffer - 0x20, 0x20)) {
        guest.valid = false;
        return;
    }
    const auto header = buffer - 0x20;
    event.asset = guest.word(header + 8);
    event.refs = guest.word(header + 0x0c);
    event.locked = guest.word(header + 0x14);
    event.cleanup_frame = guest.word(header + 0x18);
    // The allocator does not initialize this field on a new allocation.
    if (sequence_valid) event.dma_sequence = guest.word(header + 0x1c);
}

void waiting_asset(Guest& guest, det::Event& event) {
    if (event.task != 0 && ((event.old_state >= 3 && event.old_state <= 4) ||
                           (event.new_state >= 3 && event.new_state <= 4))) {
        asset_context(guest, event, guest.word(event.task + 0x1c));
    }
}
} // namespace

extern "C" void recomp_determinism_bind(std::uint8_t* rdram, recomp_context* ctx) {
    if (!det::events_enabled()) return;
    Guest guest(rdram);
    const auto packet = static_cast<std::uint32_t>(ctx->r4);
    if (!Guest::contains(packet, SK2_DET_EVENT_CONTEXT_WORDS * 4)) {
        det::record_event(det::Event{});
        return;
    }
    Bindings next;
    unsigned offset = 0;
#define READ_BINDING(name) do { \
    next.name = guest.word(packet + offset); \
    const unsigned width = offset == 0 ? 2 : 4; /* u16 global tick; other globals are words. */ \
    if (!Guest::contains(next.name, width, width)) guest.valid = false; \
    offset += 4; \
    } while (false);
    SK2_DET_EVENT_CONTEXT_FIELDS(READ_BINDING)
#undef READ_BINDING
    if (!guest.valid) { det::record_event(det::Event{}); return; }
    bindings = next;
    bound = true;

    // This is an inventory at the capture boundary, not invented earlier hits.
    auto node = guest.word(bindings.allocator_head);
    unsigned visited = 0;
    while (node != 0 && guest.valid && det::events_enabled() && visited++ < 65536) {
        if (!Guest::contains(node, 0x20)) { guest.valid = false; break; }
        if (guest.word(node + 8) != 0) {
            auto event = context(guest, SK2_DET_EVENT_cache_snapshot, false);
            asset_context(guest, event, node + 0x20);
            publish(guest, event);
        }
        node = guest.word(node + 4);
    }
    if (!guest.valid || (node != 0 && det::events_enabled())) det::record_event(det::Event{});
}

extern "C" void sk2_determinism_hook(std::uint8_t* rdram, recomp_context* ctx,
                                     unsigned kind, unsigned subject, unsigned value) {
    if (!det::events_enabled() || !bound) return;
    if (kind == 100) {
        allocation.asset = static_cast<std::uint32_t>(ctx->r4);
        allocation.flag = static_cast<std::uint32_t>(ctx->r6);
        return;
    }
    Guest guest(rdram);
    if (kind == 101) {
        const auto saved = allocation;
        allocation = {};
        if (saved.asset == 0) return; // Anonymous allocations are not cache lookups.
        const auto hit = guest.byte(saved.flag);
        if (hit > 1) guest.valid = false;
        auto event = context(guest, hit ? SK2_DET_EVENT_cache_hit : SK2_DET_EVENT_cache_miss);
        asset_context(guest, event, static_cast<std::uint32_t>(ctx->r2), hit != 0);
        event.asset = saved.asset;
        publish(guest, event);
        return;
    }
    if ((kind == SK2_DET_EVENT_task_create || kind == SK2_DET_EVENT_cache_release) && subject == 0) return;
    auto event = context(guest, kind, kind != SK2_DET_EVENT_dma_unlock && kind != SK2_DET_EVENT_cache_evict);
    switch (kind) {
    case SK2_DET_EVENT_cache_release:
    case SK2_DET_EVENT_cache_evict:
    case SK2_DET_EVENT_dma_unlock:
        asset_context(guest, event, subject);
        if (event.asset == 0 && guest.valid) return;
        if (kind == SK2_DET_EVENT_dma_unlock) {
            // Before the original unlock store, inside its interrupt-mask region.
            event.old_state = event.locked;
            event.new_state = 0;
        }
        break;
    case SK2_DET_EVENT_task_create:
        task_context(guest, event, subject);
        event.old_state = 0; // Logical creation, not a read of recycled node bytes.
        event.old_callback = 0;
        break;
    case SK2_DET_EVENT_task_state:
        task_context(guest, event, subject);
        event.new_state = value & 0xff;
        if (event.old_state == event.new_state && guest.valid) return;
        waiting_asset(guest, event);
        break;
    case SK2_DET_EVENT_task_callback:
        // subject=0 means gDMAOverlay, as used by setCallback[WithContinue].
        if (subject != 0) task_context(guest, event, subject);
        event.new_callback = value;
        if (event.old_callback == event.new_callback && guest.valid) return;
        waiting_asset(guest, event);
        break;
    case SK2_DET_EVENT_task_dispatch:
        // Only the dropped-gold movement initializer is dispatched here.
        task_context(guest, event, subject);
        asset_context(guest, event, guest.word(subject + 0x28));
        break;
    case SK2_DET_EVENT_task_cleanup:
        if (subject != 0) task_context(guest, event, subject);
        break;
    default:
        guest.valid = false;
        break;
    }
    publish(guest, event);
}

extern "C" void recomp_determinism_task_state(std::uint8_t* rdram, recomp_context* ctx) {
    sk2_determinism_hook(rdram, ctx, SK2_DET_EVENT_task_state,
                         static_cast<unsigned>(ctx->r4), static_cast<unsigned>(ctx->r5));
}

extern "C" void recomp_determinism_cache_release(std::uint8_t* rdram, recomp_context* ctx) {
    sk2_determinism_hook(rdram, ctx, SK2_DET_EVENT_cache_release,
                         static_cast<unsigned>(ctx->r4), 0);
}
