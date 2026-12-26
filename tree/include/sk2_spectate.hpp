#pragma once

// Local presentation only. The idle session thread reads the current Battle and observes live controller edges;
// the renderer and sound threads see just one atomic (owner, pane) pair. No input or guest state is redirected.
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>

namespace sk2::spectate {
namespace detail {
inline std::atomic<int> route{-1};

// Word-swizzled KSEG0 on the recomp's little-endian hosts. Validate guest pointers before following them.
struct Guest {
    const std::uint8_t* memory;
    static bool contains(std::uint32_t address, unsigned bytes) noexcept {
        // The runtime commits 512 MiB, but game and patches end at mod_rdram_start (librecomp/addresses.hpp).
        constexpr std::uint32_t limit = 0x81000000u;
        return !(address & 3) && address >= 0x80000000u && address < limit && bytes <= limit - address;
    }
    std::uint32_t word(std::uint32_t address) const noexcept {
        std::uint32_t value;
        std::memcpy(&value, memory + (address - 0x80000000u), sizeof(value));
        return value;
    }
    std::uint16_t half(std::uint32_t address) const noexcept {
        std::uint16_t value;
        std::memcpy(&value, memory + ((address - 0x80000000u) ^ 2), sizeof(value));
        return value;
    }
    std::uint8_t byte(std::uint32_t address) const noexcept { return memory[(address - 0x80000000u) ^ 3]; }
};

constexpr unsigned player_stride = 0xBE8;
struct Battle {
    std::uint32_t players = 0;
    int humans = 0;
    bool paused = false;
};

inline Battle battle(const std::uint8_t* memory, int local) noexcept {
    if (local < 0 || local >= 4) return {};
    const Guest g{memory};
    const auto session = g.word(0x800AFE8C);
    if (!Guest::contains(session, 12) || g.byte(session + 4) != 1) return {};
    const auto humans = g.byte(session + 8);
    if (humans < 2 || humans > 4 || local >= humans) return {};

    // Only handleRaceStateUpdate with the active race task owns this GameState. Reject results, loading,
    // and ambiguous or corrupt task lists rather than interpreting another overlay's allocation as racers.
    std::uint32_t gs = 0;
    for (unsigned i = 0; i < 16; ++i) {
        const auto scheduler = 0x800A2D70u + i * 0x50;
        const auto state = g.byte(scheduler + 0x18);
        if ((state != 1 && state != 3) || g.word(scheduler + 0x10) != 0x8003F368) continue;
        auto node = g.word(scheduler + 0x30);
        const auto count = g.half(scheduler + 0x48);
        if (count > 4096) return {};
        for (unsigned n = 0; node && n < count; ++n) {
            if (!Guest::contains(node, 0x24)) return {};
            if (g.byte(node + 0x0E) == 1 && g.word(node + 0x20) == 0x800B7B7C) {
                if (gs) return {};
                gs = g.word(scheduler + 0x28);
                if (!Guest::contains(gs, 0x7C)) return {};
            }
            node = g.word(node + 4);
        }
        if (node) return {};
    }
    if (!gs || g.byte(gs + 0x7A) != 8 || g.byte(gs + 0x79) != 0 || g.byte(gs + 0x5D) != humans ||
        g.byte(gs + 0x5E) != 4 || g.byte(gs + 0x5F) != humans) return {};
    const auto players = g.word(gs + 0x10);
    if (!Guest::contains(players, 4 * player_stride) || g.byte(players + local * player_stride + 0xBDA)) return {};
    return {players, humans, g.byte(gs + 0x76) != 0};
}

// Empty unless the local human has finished. A pause preserves an existing selection but can't consume a press.
inline unsigned racing(const std::uint8_t* memory, int local, bool pressing) noexcept {
    const auto race = battle(memory, local);
    if (!race.players || (pressing && race.paused)) return 0;
    const Guest g{memory};
    if (!(g.word(race.players + local * player_stride + 0xB84) & 0x80000)) return 0;
    unsigned mask = 0;
    for (int port = 0; port < race.humans; ++port) {
        const auto player = race.players + port * player_stride;
        if (port != local && !g.byte(player + 0xBDA) && !(g.word(player + 0xB84) & 0x80000)) mask |= 1u << port;
    }
    return mask;
}
} // namespace detail

inline std::uint32_t battle_players(const std::uint8_t* memory, int local) noexcept {
    return detail::battle(memory, local).players;
}

inline int view_port(int local) noexcept {
    const int route = detail::route.load(std::memory_order_relaxed);
    return route >= 0 && route / 4 == local ? route % 4 : local;
}

class Controls {
public:
    // Auto requires exactly one local human. An explicitly pinned remote pane never grants control of that port.
    void start(unsigned locals, int requested) noexcept {
        local_ = requested < 0 ? (std::has_single_bit(locals) ? std::countr_zero(locals) : -1)
                               : ((locals & (1u << requested)) ? requested : -1);
        held_ = false;
        clear();
    }
    int local() const noexcept { return local_; }

    // A physical press belongs to the frontier the player saw, not the later input-delay frame or its replays.
    void sample(const std::uint8_t* memory, std::uint64_t frontier, bool down) noexcept {
        if (local_ < 0 || held_ == down) return;
        held_ = down;
        if (!down) return;
        if (!detail::racing(memory, local_, true)) return;
        if (!presses_) first_press_ = frontier;
        ++presses_;
    }

    // A correction can take back a predicted finish. Check the *same* pre-input frontier again, never Z.
    void revisit(const std::uint8_t* memory, std::uint64_t frontier) noexcept {
        if (presses_ && frontier == first_press_ && !detail::racing(memory, local_, true)) presses_ = 0;
    }

    // Once per tick after all corrections. Wait for confirmation of the initial finish before leaving our pane.
    // Once watching, follow the next unfinished human even if the current target finishes without a new press.
    void settle(const std::uint8_t* memory, std::uint64_t confirmed) noexcept {
        if (selected_ < 0 && !presses_) return;
        const auto racing = detail::racing(memory, local_, false);
        if (!racing) { clear(); return; }
        if (selected_ < 0 && confirmed < first_press_) return;
        int next = selected_ < 0 ? local_ : selected_;
        if (!presses_ && (racing & (1u << next))) return;
        const unsigned steps = presses_ ? presses_ : 1;
        presses_ = 0;
        for (unsigned i = 0; i < steps; ++i) {
            do { next = (next + 1) % 4; } while (!(racing & (1u << next)));
        }
        selected_ = next;
        detail::route.store(local_ * 4 + next, std::memory_order_relaxed);
    }

    void clear() noexcept {
        selected_ = -1;
        presses_ = 0;
        detail::route.store(-1, std::memory_order_relaxed);
    }

private:
    int local_ = -1, selected_ = -1;
    bool held_ = false;
    unsigned presses_ = 0;
    std::uint64_t first_press_ = 0;
};
} // namespace sk2::spectate
