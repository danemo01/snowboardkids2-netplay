//
// RT64
//

#pragma once

#include <atomic>
#include <cstdint>

namespace RT64 {
    // Diagnostic counter of every CPU write RT64 makes into guest memory (RDRAM): the framebuffer readback
    // (Framebuffer::copyNativeToRAM) and the extended-GBI version hook. It is only ever read by the host application and
    // never influences rendering; relaxed increments, a few per rendered frame at most.
    struct GuestMemoryWrites {
        std::atomic<uint64_t> calls{ 0 };
        std::atomic<uint64_t> bytes{ 0 };

        void note(uint64_t byteCount) {
            calls.fetch_add(1, std::memory_order_relaxed);
            bytes.fetch_add(byteCount, std::memory_order_relaxed);
        }
    };

    inline GuestMemoryWrites &guestMemoryWrites() {
        static GuestMemoryWrites writes;
        return writes;
    }
};
