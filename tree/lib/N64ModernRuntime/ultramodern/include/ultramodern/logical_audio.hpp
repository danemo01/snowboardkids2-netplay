#pragma once

// The guest-visible audio queue of frame-step mode (what osAiGetLength reports), as plain arithmetic.
//
// In frame-step mode the AI does not play in real time: the queue drains with the logical clock (frame_step::ticks(), a
// 46.875 MHz count that advances 781250 per VI), so a run replays the same lengths whatever the host does. audio.cpp
// keeps one Queue and calls advance() before every read or append; the checkpoint domain "audio" saves it.
//
// The level is SIGNED. It may fall below zero, down to one VI of audio (lowest_level()): what the AI drained beyond what the
// guest had queued is carried and lowers the next reported length, so a guest that sizes its buffers from osAiGetLength
// makes up for it. Until 38-logical-ai-deficit the level was clamped at zero, which threw that
// shortfall away: Snowboard Kids 2 queues 352 frames per VI at 22050 Hz while the AI drains 367.5, its sizing never saw the
// difference, and it produced 4.2% too little audio for ever (in a paced session the host queue ran dry every ~1.4 s).
// The floor keeps a pause in the guest's audio (a load, a menu without sound) from building a debt that the guest would
// then repay with an oversupply. Only frame-step runs use this queue; without frame stepping osAiGetLength reads the
// host device queue and none of this applies.

#include <algorithm>
#include <cstdint>

namespace ultramodern::logical_audio {

constexpr std::uint64_t counter_hz = 46875000;  // the logical clock
constexpr std::uint32_t bytes_per_frame = 4;    // stereo, 16-bit
constexpr std::uint32_t vis_per_second = 60;

struct Queue {
    std::int64_t level = 0;      // bytes queued; negative: drained beyond what was queued (never below lowest_level())
    std::uint64_t ticks = 0;     // logical clock of the last advance
    std::uint64_t fraction = 0;  // remainder of the drained frames, in counter_hz units
    bool operator==(const Queue&) const = default;
};

// One VI of audio at `rate`, negated: the lowest level.
constexpr std::int64_t lowest_level(std::uint32_t rate) noexcept {
    return -static_cast<std::int64_t>(static_cast<std::uint64_t>(rate) * bytes_per_frame / vis_per_second);
}

// What the AI played at `rate` from the last advance until `now`.
constexpr void advance(Queue& queue, std::uint64_t now, std::uint32_t rate) noexcept {
    const auto scaled = (now - queue.ticks) * rate + queue.fraction;
    const auto frames = scaled / counter_hz;
    queue.fraction = scaled % counter_hz;
    queue.ticks = now;
    queue.level = std::max(lowest_level(rate), queue.level - static_cast<std::int64_t>(frames * bytes_per_frame));
}

constexpr void append(Queue& queue, std::uint32_t bytes) noexcept { queue.level += bytes; }

// The length the guest is told (before ultramodern's offset of half a VI): never negative.
constexpr std::uint64_t length(const Queue& queue) noexcept { return queue.level > 0 ? static_cast<std::uint64_t>(queue.level) : 0; }

// The checkpoint domain's layout: rate (u32), level (8 bytes, two's complement), ticks (u64), fraction (u64). The level
// was an unsigned 8-byte count before 38-logical-ai-deficit; the size and order are unchanged.
template <class Writer> void save(Writer& writer, std::uint32_t rate, const Queue& queue) {
    writer.put(rate);
    writer.put(queue.level);
    writer.put(queue.ticks);
    writer.put(queue.fraction);
}
template <class Reader> bool restore(Reader& reader, std::uint32_t& rate, Queue& queue) {
    std::uint32_t saved_rate = 0;
    Queue saved;
    if (!(reader.get(saved_rate) && reader.get(saved.level) && reader.get(saved.ticks) && reader.get(saved.fraction))) return false;
    rate = saved_rate;
    queue = saved;
    return true;
}

} // namespace ultramodern::logical_audio
