#pragma once

#include <cstdint>
#include <filesystem>

namespace sk2::frame_step {
void start();
void stop() noexcept;
// Opt-in parked-site audit (SK2_SITE_AUDIT_LOG, which start() applies). Exposed for the focused fixture, whose
// guest memory does not contain the game's main-tick address. Requires frame stepping to be enabled.
void start_site_audit(const std::filesystem::path& path, std::uint32_t tick_vram);
// Checkpoint/restore diagnostic marker `{"type":"marker","event":...}`; a log containing one gets header version 2.
// Called on the idle guest; no-op when no site audit is active.
void write_site_audit_marker(const char* event, std::uint64_t completed, std::uint64_t logical_vis);
}
