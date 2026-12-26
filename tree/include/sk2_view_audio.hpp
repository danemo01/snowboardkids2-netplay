#pragma once

#include <cstddef>
#include <cstdint>

enum class RspExitReason;

namespace sk2::view_audio {
// These outputs belong to the local presentation, never the guest or peer digest.
RspExitReason mix(std::uint8_t* rdram, std::uint32_t ucode);
std::int16_t* samples(std::int16_t* original, std::size_t count) noexcept;
void checkpoint(std::uint64_t frame, bool restore);
}

extern "C" {
void sk2_audio_position(std::uint8_t* rdram, unsigned position, unsigned sound, unsigned rider);
void sk2_audio_spatial(std::uint8_t* rdram, unsigned index, unsigned result);
void sk2_audio_announcement(std::uint8_t* rdram, unsigned result, unsigned rider, unsigned place_port);
void sk2_audio_prepare(std::uint8_t* rdram, unsigned task);
}
