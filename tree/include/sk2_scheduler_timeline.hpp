#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>

namespace sk2::determinism {
inline constexpr std::uint64_t scheduler_last_frame_max = (UINT64_MAX >> 2) - 1;
inline constexpr std::size_t scheduler_timeline_capacity = 65536;
// Control thread only: install before producers; stop closes/drains admission.
// Existing paths are never replaced. Capture callbacks never allocate or do IO.
bool start_scheduler_timeline(const std::filesystem::path& path, std::uint64_t last_frame,
                              std::string_view determinism_log = {});
bool stop_scheduler_timeline(bool identity_overflow = false) noexcept;
// Serialized guest boundary hooks; independent of AuditClock and input tapes.
void scheduler_input_prepare() noexcept;
void scheduler_input_end() noexcept;
} // namespace sk2::determinism
