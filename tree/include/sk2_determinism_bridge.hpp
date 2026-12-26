#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include "recomp.h"
#include "sk2_determinism_hooks.h"

namespace sk2::determinism {
// Fingerprints the same bytes registered with the runtime, without retaining a copy.
void remember_embedded_mod(const char* id, const uint8_t* data, size_t size);
// Runtime has joined its producers; finalize input before the diagnostic footer.
bool finish_input_session();
// Checkpoint support: the tape session flags (class A: asserted equal at capture and restore, never rewritten).
struct InputSessionView {
    bool boot_seen, requested, prepared, failed;
};
InputSessionView input_session_view() noexcept;
// This program as a session's identity knows it: the fingerprint of the executable file (read once per run) and the
// project version. For the lobby, which reports its build before any session exists. Throws when the file cannot be read.
void build_identity(std::string& build_hash, std::string& build_version);
}

extern "C" void recomp_determinism_enabled(uint8_t* rdram, recomp_context* ctx);
extern "C" void recomp_determinism_rounding_mode(uint8_t* rdram, recomp_context* ctx);
extern "C" void recomp_determinism_tick(uint8_t* rdram, recomp_context* ctx);
