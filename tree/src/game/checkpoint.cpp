#include "sk2_checkpoint.hpp"
#include "sk2_view_audio.hpp"
#include "sk2_determinism_audits.hpp"
#include "sk2_determinism_bridge.hpp"
#include "sk2_frame_step.hpp"
#include "sk2_input.hpp"
#include "sk2_tape_domain.hpp"
#include "sk2_input_bridge.hpp"

#include "librecomp/addresses.hpp"
#include "librecomp/checkpoint.hpp"
#include "ultramodern/checkpoint.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/scheduler_observer.hpp"
#include "ultramodern/ultramodern.hpp"

#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace sk2::checkpoint {
namespace {
namespace ckpt = ultramodern::checkpoint;

const char* environment(const char* name) {
    const auto* value = std::getenv(name);
    return value && *value ? value : nullptr;
}

// ---- site whitelist: the at-rest flat sites observed at every frontier of the real run ---------------------------
struct AllowedSite { std::uint32_t entry, site; };
constexpr std::array<AllowedSite, 12> allowed_sites{{
    {0x80070448, 0x80070474}, // vi: recv viEventQueue
    {0x800706B8, 0x800706E0}, // sched: recv schedQueue
    {0x800709B8, 0x80070A00}, // display D1
    {0x800709B8, 0x80070A40}, // display D2
    {0x800709B8, 0x80070B18}, // display D7
    {0x8007091C, 0x80070938}, // audio: recv audioTaskQueue
    {0x800397CC, 0x800397F4}, // controller: recv gControllerCommandQueue
    {0x80071000, 0x80071044}, // audioManager: recv retraceQueue
    {0x8003B6B4, 0x8003B6E8}, // pi: recv gDmaMsgQueue
    {0x80057614, 0x80057648}, // audioCommand: recv audioCommandQueue
    {0x8006DA40, 0x8006DB08}, // main A: recv mainMessageQueue
    {0x8006DA40, 0x8006DBB0}, // main B: processControllerInputs admission wait
}};
bool site_allowed(std::uint32_t entry, std::uint32_t site) {
    for (const auto& allowed : allowed_sites) if (allowed.entry == entry && allowed.site == site) return true;
    return false;
}

// ---- RDRAM extents ----------------------------------------------------------------------------------------------
// Every extent is page aligned (the core refuses otherwise: the verify scan and the memcpy/zero-fill rely on it).
//   1. [0x80000000, +8 MiB)                   game RAM
//   2. [cart_handle, mod_rdram_start)         PI handles and the whole patch region (.text/.data and the .bss behind them)
//   3. [mod_rdram_start, heap_high_water)     code-mod sections, the o1heap instance and everything the heap has written
// Extent 2 ends at mod_rdram_start because patches/patches.ld ASSERTs that the patch image ends at PATCH_RAM_END, and
// CMakeLists.txt checks at configure time that PATCH_RAM_END equals recomp::mod_rdram_start (patches.ld:2, addresses.hpp).
// Extent 3 ends at the heap's tracked high-water mark rounded up to a page (librecomp/src/heap.cpp), which the "heap"
// domain restores: a restore zero-fills any growth beyond the captured bound (core zero_uncovered) and then resets the
// mark, so a restored branch has the extents of its checkpoint.
static_assert(recomp::cart_handle < recomp::patch_rdram_start && recomp::patch_rdram_start < recomp::mod_rdram_start);
static_assert((recomp::cart_handle & 0xFFF) == 0 && (recomp::mod_rdram_start & 0xFFF) == 0 && (recomp::patch_rdram_start & 0xFFF) == 0,
              "extent boundaries must be page aligned");
std::vector<ckpt::Extent> extents(RDRAM_ARG1) {
    constexpr std::uint32_t page = 0x1000;
    std::vector<ckpt::Extent> result;
    result.push_back({0x80000000u, 0x00800000u}); // 8 MiB game RAM
    const auto handles = static_cast<std::uint32_t>(recomp::cart_handle);
    const auto mods = static_cast<std::uint32_t>(recomp::mod_rdram_start);
    result.push_back({handles, mods - handles});
    const std::uint64_t top = recomp::heap_high_water(); // 0 before init_heap
    if (top > mods) {
        const auto end = static_cast<std::uint32_t>((top + page - 1) & ~std::uint64_t(page - 1));
        result.push_back({mods, end - mods});
    }
    return result;
}

// ---- native recomp_context registry -----------------------------------------------------------------------------
struct LiveContext {
    PTR(OSThread) thread = NULLPTR;
    recomp_context* live = nullptr;
    std::vector<std::uint8_t> staged;
    bool has_staged = false;
};
std::array<LiveContext, 32> registry;

LiveContext* find_context(PTR(OSThread) thread, bool create) {
    for (auto& entry : registry) if (entry.thread == thread && entry.live) return &entry;
    if (!create) return nullptr;
    for (auto& entry : registry) if (!entry.live) { entry.thread = thread; return &entry; }
    return nullptr;
}

static_assert(offsetof(recomp_context, r31) - offsetof(recomp_context, r0) == 31 * sizeof(gpr));
static_assert(offsetof(recomp_context, f31) - offsetof(recomp_context, f0) == 31 * sizeof(fpr));

void write_context(const recomp_context& ctx, std::vector<std::uint8_t>& blob) {
    ckpt::BlobWriter writer(blob);
    writer.put_bytes(&ctx.r0, 32 * sizeof(gpr));
    writer.put_bytes(&ctx.f0, 32 * sizeof(fpr));
    writer.put(ctx.hi);
    writer.put(ctx.lo);
    writer.put(ctx.status_reg);
    writer.put(ctx.mips3_float_mode); // f_odd is a pointer into this context: rebuilt, never copied
}
bool read_context(const std::vector<std::uint8_t>& blob, recomp_context& ctx) {
    ckpt::BlobReader reader(blob);
    recomp_context loaded = ctx;
    const bool ok = reader.get_bytes(&loaded.r0, 32 * sizeof(gpr)) && reader.get_bytes(&loaded.f0, 32 * sizeof(fpr)) &&
        reader.get(loaded.hi) && reader.get(loaded.lo) && reader.get(loaded.status_reg) &&
        reader.get(loaded.mips3_float_mode) && reader.done();
    if (!ok) return false;
    ctx = loaded;
    ctx.f_odd = ctx.mips3_float_mode ? &ctx.f1.u32l : &ctx.f0.u32h; // as the FR-mode switch in librecomp does
    return true;
}

bool thread_save(PTR(OSThread) thread, std::vector<std::uint8_t>& blob) {
    const auto* entry = find_context(thread, false);
    if (!entry) return false;
    write_context(*entry->live, blob);
    return true;
}
void thread_stage(PTR(OSThread) thread, const std::vector<std::uint8_t>& blob) {
    if (auto* entry = find_context(thread, false)) {
        entry->staged = blob;
        entry->has_staged = true;
    }
}

// ---- preconditions and markers ----------------------------------------------------------------------------------
bool validate(RDRAM_ARG bool restore, std::string& why) {
    if (ultramodern::scheduler_observer_enabled()) { why = "scheduler timeline capture active (SK2_SCHEDULER_LOG)"; return false; }
    const auto mode = sk2::input::mode();
    if (mode == sk2::input::Mode::record) {
        why = "input session is recording (SK2_INPUT_RECORD): the tape is append-only";
        return false;
    }
    if (restore && mode != sk2::input::Mode::replay && mode != sk2::input::Mode::session) {
        why = "restore requires SK2_INPUT_REPLAY or a rollback session";
        return false;
    }
    if (!restore) { // a slot must not capture speculative history
        why = sk2::input::override_checkpoint_refusal();
        if (!why.empty()) return false;
    }
    if (!sk2::determinism::restore_marker_available()) {
        why = "determinism log active without SK2_DETERMINISM_AUDITS=1: no marker channel";
        return false;
    }
    if (sk2::input::transaction_open()) {
        why = "mid-input transaction: sk2 input restore_pending/audit pairing open";
        return false;
    }
    if (!mod_data_api_empty()) {
        why = "mod data API state is not checkpointable";
        return false;
    }
    std::string heap_why;
    if (!recomp::heap_extent_check(rdram, heap_why)) {
        why = "heap high-water invariant not established: " + heap_why;
        return false;
    }
    return true;
}
// The determinism log (version 6) gets, in this order and through the same ring as every other record, for a checkpoint
// `frontier(F)` (reported by the core just before) then `checkpoint(F)`, and for a restore `restore(F)` immediately
// followed by `frontier(F)`; the site-audit log gets its marker. Nothing is written for a refused or verify-only operation.
void marker(RDRAM_ARG const char* event, std::uint64_t completed, std::uint64_t logical_vis) {
    sk2::frame_step::write_site_audit_marker(event, completed, logical_vis);
    sk2::view_audio::checkpoint(completed, std::strcmp(event, "restore") == 0);
    if (std::strcmp(event, "restore") == 0) sk2::determinism::record_restore(completed, logical_vis);
    else sk2::determinism::record_checkpoint(completed, logical_vis);
}
void frontier(RDRAM_ARG std::uint64_t completed, std::uint64_t logical_vis) {
    sk2::determinism::record_frontier(completed, logical_vis);
}

// ---- SK2-owned domains ------------------------------------------------------------------------------------------
// Replay cursor (class R). The tape content hash was fixed at load, so only the index moves. The digest is the cursor alone
// (include/sk2_tape_domain.hpp): a replay and the rollback session that wrote its tape must digest equal at every frontier.
bool tape_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) { return sk2::tape_domain::save(blob); }
bool tape_check(RDRAM_ARG const std::vector<std::uint8_t>& blob, std::string& refusal) { return sk2::tape_domain::check(blob, refusal); }
void tape_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) { sk2::tape_domain::restore(blob); }

// Input audit clock and recorder state (class R): the input pairing and the race/tick numbering of the tick records,
// both assigned by the producer. The writer-side totals (seq, footer counts, audit hash) are append-only and never rewound.
bool audit_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string& refusal) {
    const auto clock = sk2::determinism::audit_clock_get();
    const auto pairing = sk2::determinism::pairing_get();
    if (pairing.awaiting_input_after) {
        refusal = "input audit pairing open (input_before without input_after)";
        return false;
    }
    ckpt::BlobWriter writer(blob);
    writer.put(clock.frame);
    writer.put(static_cast<std::uint8_t>(clock.phase));
    writer.put(clock.started);
    writer.put(pairing.next_input_frame);
    writer.put(pairing.producer_in_race);
    writer.put(pairing.race_entries);
    writer.put(pairing.race_tick);
    return true;
}
void audit_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    ckpt::BlobReader reader(blob);
    sk2::determinism::AuditClock clock;
    sk2::determinism::Pairing pairing;
    std::uint8_t phase = 0;
    if (reader.get(clock.frame) && reader.get(phase) && reader.get(clock.started) &&
        reader.get(pairing.next_input_frame) && reader.get(pairing.producer_in_race) &&
        reader.get(pairing.race_entries) && reader.get(pairing.race_tick)) {
        clock.phase = static_cast<sk2::determinism::AuditPhase>(phase);
        sk2::determinism::audit_clock_set(clock);
        sk2::determinism::pairing_set(pairing);
    }
}

// Tape session flags (class A): asserted equal at restore, never rewritten.
bool session_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) {
    const auto view = sk2::determinism::input_session_view();
    ckpt::BlobWriter writer(blob);
    writer.put(view.boot_seen);
    writer.put(view.requested);
    writer.put(view.prepared);
    writer.put(view.failed);
    return true;
}
bool session_check(RDRAM_ARG const std::vector<std::uint8_t>& blob, std::string& refusal) {
    std::vector<std::uint8_t> now;
    std::string unused;
    session_save(PASS_RDRAM now, unused);
    if (now != blob) {
        refusal = "the input session state changed since the checkpoint";
        return false;
    }
    return true;
}
void session_restore(RDRAM_ARG const std::vector<std::uint8_t>&) {}

} // namespace

bool resume_site_allowed(std::uint32_t entry, std::uint32_t site) { return site_allowed(entry, site); }

void thread_created(uint8_t* rdram, recomp_context* ctx) {
    if (!ckpt::enabled()) return;
    const auto thread = ultramodern::this_thread();
    auto* entry = find_context(thread, true);
    if (!entry) throw std::runtime_error("checkpoint context registry capacity exceeded");
    entry->thread = thread;
    entry->live = ctx; // a rewound thread re-enters with a new stack frame: always rebind
    if (ultramodern::frame_step::resuming() && entry->has_staged) {
        entry->has_staged = false;
        if (!read_context(entry->staged, *ctx)) ultramodern::frame_step::fail("restore: malformed thread context snapshot");
    }
}

void start() {
    const auto* enabled = environment("SK2_CHECKPOINT");
    const auto* trace = environment("SK2_CHECKPOINT_TRACE");
    const auto* verify = environment("SK2_CHECKPOINT_VERIFY_EXTENT");
    const auto* timing = environment("SK2_CHECKPOINT_TIMING");
    const auto* lean = environment("SK2_CHECKPOINT_LEAN");
    if (!enabled) {
        if (trace || verify || timing || lean)
            throw std::runtime_error("SK2_CHECKPOINT_TRACE, SK2_CHECKPOINT_VERIFY_EXTENT, SK2_CHECKPOINT_TIMING and SK2_CHECKPOINT_LEAN require SK2_CHECKPOINT=1");
        return;
    }
    if (std::string(enabled) != "1") throw std::runtime_error("SK2_CHECKPOINT must be 1 when set");
    if (verify && std::string(verify) != "1") throw std::runtime_error("SK2_CHECKPOINT_VERIFY_EXTENT must be 1 when set");
    if (lean && std::string(lean) != "1") throw std::runtime_error("SK2_CHECKPOINT_LEAN must be 1 when set");
    if (lean && trace) throw std::runtime_error("SK2_CHECKPOINT_LEAN is incompatible with SK2_CHECKPOINT_TRACE (its frontier lines are RDRAM hashes)");
    if (!ultramodern::frame_step::enabled()) throw std::runtime_error("SK2_CHECKPOINT requires SK2_FRAME_STEP=1");
    ckpt::Config config;
    config.extents = extents;
    config.address_limit = static_cast<std::uint32_t>(recomp::mem_size);
    config.verify_extent = verify != nullptr;
    config.lean = lean != nullptr;
    config.site_allowed = site_allowed;
    config.validate = validate;
    config.thread_save = thread_save;
    config.thread_stage = thread_stage;
    config.marker = marker;
    config.frontier = frontier;
    ckpt::enable(config);
    ckpt::register_timer_domain();
    ckpt::register_audio_domain();
    ckpt::register_input_domain();
    ckpt::register_events_domain();
    recomp::register_checkpoint_domains();
    ckpt::register_domain({"sk2_tape", tape_save, tape_restore, tape_check});
    ckpt::register_domain({"sk2_audit", audit_save, audit_restore, nullptr});
    ckpt::register_domain({"sk2_session", session_save, session_restore, session_check});
    if (trace) ckpt::open_trace(std::filesystem::path(reinterpret_cast<const char8_t*>(trace)));
    if (timing)
        ultramodern::frame_step::timing::open(std::filesystem::path(reinterpret_cast<const char8_t*>(timing)),
                                              lean != nullptr, trace != nullptr, verify != nullptr);
}

} // namespace sk2::checkpoint

namespace sk2::checkpoint { bool resume_site_allowed(std::uint32_t entry, std::uint32_t site); }

extern "C" unsigned sk2_resume_site(uint8_t* rdram, recomp_context*) {
    const auto site = ultramodern::frame_step::take_resume_site();
    if (site) {
        const auto* context = TO_PTR(OSThread, ultramodern::this_thread())->context;
        if (!context || !sk2::checkpoint::resume_site_allowed(context->park.entry, site))
            ultramodern::frame_step::fail("restore: resume site is not whitelisted for this thread");
    }
    return site;
}
