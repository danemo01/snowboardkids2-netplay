#pragma once

#include "recomp.h"

namespace sk2::input {
// The pinned game's initialized, pre-first-tick simulation input state.
bool guest_boot_valid(uint8_t* rdram) noexcept;
// True between sk2_input_begin and sk2_input_end: a checkpoint is refused inside that bracket.
bool transaction_open() noexcept;
}

// us.toml invokes these at the original main/input instruction boundaries.
extern "C" void sk2_input_boot(uint8_t* rdram, recomp_context* ctx);
extern "C" void sk2_input_prepare(uint8_t* rdram, recomp_context* ctx);
extern "C" int sk2_input_begin(uint8_t* rdram, recomp_context* ctx);
extern "C" void sk2_input_end(uint8_t* rdram, recomp_context* ctx);
extern "C" void sk2_input_abort();
