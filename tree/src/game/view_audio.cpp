#include "sk2_view_audio.hpp"
#include "sk2_spectate.hpp"
#include "sk2_view.hpp"
#include "librecomp/rsp.hpp"

#include <array>
#include <cstring>
#include <vector>

extern RspUcodeFunc aspMain;

namespace sk2::view_audio {
namespace {
using spectate::detail::Guest;
constexpr unsigned kseg = 0x80000000u, physical = 0xffffff;
constexpr unsigned manager = 0x800A2990, heap = 0x800A64D8, synth = 0x800A8FC8;
constexpr unsigned voice_count = 24;

// The game drains one spatial queue per tick. Unchannelled impacts need their owner
// carried through that queue and then through the lifetime of the libmus handle.
struct Owners {
    std::array<int, 32> queued{}; // port + 1, zero for shared course effects
    struct Sound { unsigned handle; int owner; };
    std::array<Sound, 64> sounds{};
    unsigned next = 0;

    void remember(unsigned handle, int owner) {
        if (!handle || !owner) return;
        for (auto& sound : sounds) {
            if (sound.handle == handle) { sound.owner = owner; return; }
        }
        sounds[next++ % sounds.size()] = {handle, owner};
    }
    int owner_of(unsigned handle) const {
        for (const auto& sound : sounds) if (sound.handle == handle) return sound.owner;
        return 0;
    }
};

struct Playback {
    Owners owners;
    int port = -1;
    unsigned delay = 0;
    std::vector<std::uint8_t> reverb;
    std::int16_t* buffer = nullptr;
    std::vector<std::int16_t> pcm;
};
Playback playback;

int target() { return view::own() ? view::report().port : -1; }
int rider_owner(unsigned players, unsigned address) {
    if (players) for (unsigned i = 0; i < 4; ++i)
        if (address == players + i * spectate::detail::player_stride) return i + 1;
    return 0;
}

// Word 1 of A_ENVMIXER is the physical voice's envelope state address. The
// libmus voiceIndex parameter is an effects setting, NOT a controller port.
struct Muted {
    unsigned count = 0;
    std::array<unsigned, voice_count> env{};
    bool contains(unsigned address) const {
        for (unsigned i = 0; i < count; ++i) if (env[i] == address) return true;
        return false;
    }
};

bool voices(Guest g, int port, Muted& muted) {
    const unsigned mgr = g.word(manager), n = g.word(0x800A64E8);
    const unsigned voices = g.word(0x800A64EC), channels = g.word(0x800A64F0);
    if (!Guest::contains(mgr, 0x88) || !n || n > voice_count ||
        !Guest::contains(voices, n * 0x1C) || !Guest::contains(channels, n * 0x134)) return false;
    for (unsigned slot = 0; slot < 8; ++slot) {
        // Slots 0..3 also serve non-rider effects outside board movement.
        const auto id = g.half(mgr + 0x64 + 2 * slot);
        if (slot < 4 && !(id >= 1 && id <= 6) && id != 0x1B && id != 0x24) continue;
        playback.owners.remember(g.word(mgr + 0x24 + 4 * slot), 1 + slot % 4);
    }
    for (unsigned i = 0; i < n; ++i) {
        const unsigned channel = channels + i * 0x134;
        if (!g.half(channel + 0xA2)) continue; // music
        const int owner = playback.owners.owner_of(g.word(channel + 0x44));
        if (!owner || owner == port + 1) continue;
        const unsigned pv = g.word(voices + i * 0x1C + 8);
        if (!Guest::contains(pv, 0xA4)) continue;
        const auto env = g.word(pv + 0xA0);
        if (Guest::contains(env, 80)) muted.env[muted.count++] = env & physical;
    }
    return true;
}

// Only the RSP's 24-bit DMA address space is reserved. Touch the audio heap
// and referenced ADPCM books, not a copy of guest RAM per audio task.
alignas(16) std::uint8_t shadow[1 << 24];
struct Mix {
    unsigned commands = 0, size = 0, output = 0, bytes = 0;
};
Mix prepared;

bool prepare(Guest g, unsigned task, int port, Mix& mix) {
    Muted muted;
    if (!Guest::contains(task, 0x40) || !voices(g, port, muted)) return false;
    const unsigned base = g.word(heap), length = g.word(heap + 8);
    if (!length || !Guest::contains(base, length)) return false;
    const auto inside = [=](unsigned addr, unsigned size) {
        return addr >= (base & physical) && size <= length && addr - (base & physical) <= length - size;
    };
    mix.commands = g.word(task + 0x30) & physical;
    mix.size = g.word(task + 0x34);
    if (!mix.size || ((mix.commands | mix.size) & 7) || !inside(mix.commands, mix.size)) return false;
    std::memcpy(shadow + (base & physical), g.memory + (base & physical), length);

    // ALFx's circular delay includes ALL riders in the original pass. Keep our
    // own wet signal across tasks, starting clean on a change of listener.
    const unsigned aux = g.word(synth + 0x34);
    unsigned delay = 0, delay_bytes = 0;
    if (Guest::contains(aux, 0x40)) {
        delay = g.word(aux + 0x34) & physical;
        const auto samples = g.word(aux + 0x3C);
        if (delay && samples && samples <= length / 2 && inside(delay, samples * 2)) delay_bytes = samples * 2;
    }
    if (port != playback.port || playback.delay != delay || playback.reverb.size() != delay_bytes)
        playback.reverb.assign(delay_bytes, 0);
    playback.delay = delay;
    playback.port = port;
    if (delay_bytes) std::memcpy(shadow + delay, playback.reverb.data(), delay_bytes);

    bool interleaved = false;
    unsigned bytes = 0;
    for (unsigned p = mix.commands; p < mix.commands + mix.size; p += 8) {
        const unsigned w0 = g.word(kseg + p), w1 = g.word(kseg + p + 4), addr = w1 & physical;
        switch (w0 >> 24) {
        case 3: // A_ENVMIXER: omit both dry and wet contribution in the private list only.
            if (muted.contains(addr)) std::memset(shadow + p, 0, 8); // A_SPNOOP
            break;
        case 8: bytes = w1 & 0xffff; break; // A_SETBUFF
        case 11: { // A_LOADADPCM books can be in an instrument bank outside the heap.
            const unsigned size = ((w0 & 0xffff) + 7) & ~7u;
            if (!Guest::contains(kseg + addr, size)) return false;
            if (!inside(addr, size)) std::memcpy(shadow + addr, g.memory + addr, size);
            break;
        }
        case 13: interleaved = true; break; // A_INTERLEAVE
        case 6: // A_SAVEBUFF: only the interleaved slices go to AI, never a delay-line write.
            if (!interleaved) break;
            if (!mix.bytes) mix.output = addr;
            if (!bytes || (bytes & 3) || addr != mix.output + mix.bytes || !inside(addr, bytes)) return false;
            mix.bytes += bytes;
            interleaved = false;
            break;
        }
    }
    return mix.bytes && !interleaved;
}
} // namespace

extern "C" void sk2_audio_position(std::uint8_t* ram, unsigned pos, unsigned sound, unsigned rider) {
    const int port = target();
    if (port < 0) return;
    const Guest g{ram};
    const auto mgr = g.word(manager);
    if (!Guest::contains(mgr, 0x88)) return;
    const auto index = g.word(mgr + 0x84);
    if (index >= playback.owners.queued.size()) return;
    const auto players = spectate::battle_players(ram, port);
    int owner = rider_owner(players, pos - 0x434); // Player.worldPos
    // updateItemBox queues the box position instead, retaining its buyer in s0.
    if (!owner && (sound == 8 || sound == 9)) owner = rider_owner(players, rider);
    playback.owners.queued[index] = owner;
}

extern "C" void sk2_audio_spatial(std::uint8_t* ram, unsigned index, unsigned result) {
    if (target() < 0 || index >= playback.owners.queued.size() || !Guest::contains(result, 4)) return;
    playback.owners.remember(Guest{ram}.word(result), playback.owners.queued[index]);
    playback.owners.queued[index] = 0;
}

extern "C" void sk2_audio_announcement(std::uint8_t* ram, unsigned result, unsigned rider, unsigned place_port) {
    const int port = target();
    if (port < 0 || !Guest::contains(result, 4)) return;
    const Guest g{ram};
    const unsigned id = g.word(0x800A2D1C);
    int owner = 0;
    if (id >= 0x11C && id <= 0x121) owner = rider_owner(spectate::battle_players(ram, port), rider);
    else if (((id >= 0x118 && id <= 0x11A) || id == 0x134) && place_port < 4) owner = place_port + 1;
    else if (id == 0x116 || id == 0x117) owner = 1; // halo is only triggered for player zero
    playback.owners.remember(g.word(result), owner);
}

extern "C" void sk2_audio_prepare(std::uint8_t* ram, unsigned task) {
    const int port = target();
    prepared = {};
    playback.buffer = nullptr;
    if (port < 0 || !spectate::battle_players(ram, port)) {
        if (playback.port >= 0) playback = {};
        return;
    }
    Mix mix;
    if (prepare({ram}, task, port, mix)) prepared = mix;
}

// audioCreateAndScheduleTask queues the previous AI buffer before submitting
// the next OSTask. The RSP worker completes one task before the next is built.
RspExitReason mix(std::uint8_t* ram, std::uint32_t ucode) {
    const Mix task = prepared;
    prepared = {};
    if (task.bytes && (Guest{dmem}.word(kseg + 0xFF0) & physical) == task.commands &&
        Guest{dmem}.word(kseg + 0xFF4) == task.size) {
        std::array<std::uint8_t, 0x1000> saved;
        std::memcpy(saved.data(), dmem, saved.size());
        const auto result = aspMain(shadow, ucode);
        std::memcpy(dmem, saved.data(), saved.size());
        if (result == RspExitReason::Broke) {
            playback.pcm.resize(task.bytes / 2);
            std::memcpy(playback.pcm.data(), shadow + task.output, task.bytes);
            playback.buffer = reinterpret_cast<std::int16_t*>(ram + task.output);
            if (!playback.reverb.empty())
                std::memcpy(playback.reverb.data(), shadow + playback.delay, playback.reverb.size());
        }
    }
    return aspMain(ram, ucode); // the sole writer of guest audio state and final RSP DMEM
}

std::int16_t* samples(std::int16_t* original, std::size_t count) noexcept {
    return playback.buffer == original && playback.pcm.size() == count ? playback.pcm.data() : original;
}

void checkpoint(std::uint64_t frame, bool restore) {
    if (!view::own()) return;
    // Only local output rewinds here. No host pointers, samples or per-listener
    // decisions may enter checkpoint digests. Frontiers have no in-flight task.
    struct Slot { std::uint64_t frame = UINT64_MAX; Playback state; };
    static std::array<Slot, 13> history; // rollback window (12) plus current frontier
    auto& slot = history[frame % history.size()];
    if (restore) {
        prepared = {};
        if (slot.frame == frame) playback = slot.state;
        else playback = {};
    } else {
        slot.frame = frame;
        slot.state = playback;
    }
}
} // namespace sk2::view_audio
