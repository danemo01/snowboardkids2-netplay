#pragma once

#include "recomp.h"

// Opt-in in-memory checkpoint/restore of a paused frame-step frontier (SK2_CHECKPOINT=1). The runtime-side protocol is
// ultramodern/checkpoint.hpp; this is the SK2 glue: environment, site whitelist, per-thread recomp_context registry and
// the SK2-owned state domains. Diagnostic/engineering tool only; see README and ROLLBACK.md gate G.
namespace sk2::checkpoint {
// After sk2::frame_step::start(), before the runtime starts. Throws std::runtime_error on misconfiguration:
// SK2_CHECKPOINT=1 (requires SK2_FRAME_STEP=1), SK2_CHECKPOINT_TRACE=<fresh path>, SK2_CHECKPOINT_VERIFY_EXTENT=1.
void start();
// GameEntry::thread_create_callback: registers each guest thread's live context and, on a rewind re-entry, loads the
// staged snapshot into it. Inert unless checkpointing is enabled.
void thread_created(uint8_t* rdram, recomp_context* ctx);
// True while no mod data API object (recomp_data_api.cpp hashmaps, hashsets, slotmaps) exists. Their native state is not
// captured by any domain, so checkpoint and restore refuse otherwise.
bool mod_data_api_empty();
}

// Generated entry-function dispatch hooks call this first (Stage 3): the parked call site to resume at, or 0.
extern "C" unsigned sk2_resume_site(uint8_t* rdram, recomp_context* ctx);
