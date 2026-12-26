#pragma once

#include "sk2_determinism_audits.hpp"

namespace sk2::determinism {
// Serialized guest execution only; prepare is after tape validation/EOF check.
void prepare_input_audit(std::uint8_t* rdram) noexcept;
void stamp_audit(std::uint8_t* rdram, Audit& audit) noexcept;
std::uint64_t audit_frame() noexcept;
// Main control thread: before recomp::start and after its producer joins.
void install_delivery_audits() noexcept;
void uninstall_delivery_audits() noexcept;
} // namespace sk2::determinism
