#pragma once

// Opt-in in-memory checkpoint / restore of a paused frame-step frontier (Gate G). One slot. Everything here runs on
// the idle guest at the settled frontier, holding the execution baton with every other guest parked, the presentation
// gate closed and every native reader retired. A refusal is read-only and never fatal; any failure after the first
// mutation of a restore is frame_step::fail. See local design contract sk2-checkpoint-design.md.

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "ultramodern/ultra64.h"

namespace ultramodern::checkpoint {

struct Extent {
    std::uint32_t address = 0, size = 0; // guest KSEG0 address, byte count
};

// Append/read helpers for domain blobs (trivially copyable values only).
class BlobWriter {
public:
    explicit BlobWriter(std::vector<std::uint8_t>& out) : out_(out) { out_.clear(); }
    template <class T> void put(const T& value) {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
        out_.insert(out_.end(), bytes, bytes + sizeof(T));
    }
    void put_bytes(const void* data, std::size_t size) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        out_.insert(out_.end(), bytes, bytes + size);
    }
private:
    std::vector<std::uint8_t>& out_;
};
class BlobReader {
public:
    explicit BlobReader(const std::vector<std::uint8_t>& in) : in_(in) {}
    template <class T> bool get(T& value) { return get_bytes(&value, sizeof(T)); }
    bool get_bytes(void* data, std::size_t size) {
        if (failed_ || in_.size() - at_ < size) { failed_ = true; return false; }
        std::memcpy(data, in_.data() + at_, size);
        at_ += size;
        return true;
    }
    bool ok() const noexcept { return !failed_; }
    bool done() const noexcept { return !failed_ && at_ == in_.size(); }
private:
    const std::vector<std::uint8_t>& in_;
    std::size_t at_ = 0;
    bool failed_ = false;
};

// One piece of native state. The digest of a domain is the FNV-1a-64 of its `save` blob, so `save` must be a pure,
// deterministic function of the state it owns. `save` may refuse (class A: an assertion that the state is quiescent).
// `check` is an optional restore preflight (read-only) that may refuse a restore the blob can no longer be applied to.
struct Domain {
    const char* name = "";
    bool (*save)(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string& refusal) = nullptr;
    void (*restore)(RDRAM_ARG const std::vector<std::uint8_t>& blob) = nullptr;
    bool (*check)(RDRAM_ARG const std::vector<std::uint8_t>& blob, std::string& refusal) = nullptr;
};

struct Config {
    // Guest memory to capture, evaluated at every capture/hash (heap extents may grow). Every extent must be a whole
    // number of 4 KiB pages starting on a page boundary inside [0x80000000, 0x80000000 + address_limit): a capture or
    // restore refuses ("extents must be page aligned") otherwise, which is also what makes the verify scan exact.
    std::vector<Extent> (*extents)(RDRAM_ARG1) = nullptr;
    // With verify_extent: refuse a capture if any non-zero RDRAM page not wholly inside the extents lies in
    // [0x80000000, 0x80000000 + address_limit) (the proof that the extents are sufficient).
    std::uint32_t address_limit = 0;
    bool verify_extent = false;
    // Whitelist of at-rest flat sites: (thread entry vram, call-site vram).
    bool (*site_allowed)(std::uint32_t entry, std::uint32_t site) = nullptr;
    // Game-level preconditions (input mode, log channels, heap/mod-API state ...). restore==false for a capture.
    bool (*validate)(RDRAM_ARG bool restore, std::string& refusal) = nullptr;
    // Per-thread native context (recomp_context) blob; may produce an empty blob. thread_stage is called just before the
    // thread is rewound so that the context callback of its re-entry can load it.
    bool (*thread_save)(PTR(OSThread) thread, std::vector<std::uint8_t>& blob) = nullptr;
    void (*thread_stage)(PTR(OSThread) thread, const std::vector<std::uint8_t>& blob) = nullptr;
    // Called on the idle thread when a checkpoint/restore is performed (diagnostic-log markers).
    void (*marker)(RDRAM_ARG const char* event, std::uint64_t completed, std::uint64_t logical_vis) = nullptr;
    // Called on the idle thread for every distinct paused frontier (the same dedupe as the trace's frontier line, whether
    // or not a trace is open) and once for the restored frontier, directly after marker("restore"). The sequence of
    // frontier/marker calls is exactly the sequence of frontier/marker lines of the trace file.
    void (*frontier)(RDRAM_ARG std::uint64_t completed, std::uint64_t logical_vis) = nullptr;
    std::uint32_t watchdog_ms = 5000; // per rewound thread: time allowed to re-park and hand the baton back
    // SK2_CHECKPOINT_LEAN: measure the inherent save/restore path. A capture takes no RDRAM hash and no chunk hashes (the
    // slot's hash is 0) and a restore skips the final RDRAM hash comparison; validation, the park check, the domain
    // digest comparison and the park comparison still run. `restore --verify-only` is refused (it is a hash comparison).
    // Incompatible with the trace (its frontier lines are RDRAM hashes).
    bool lean = false;
};

// After frame_step::enable(), before runtime threads start. Installs the operation handler and park tracking and
// registers the built-in "frame_step" and "message_queues" domains. Throws std::runtime_error on misuse.
void enable(const Config& config);
bool enabled() noexcept;
bool lean() noexcept; // the active configuration's lean flag
void register_domain(const Domain& domain);

// Domains that live in other translation units; each defined next to the state it owns. Call only for the units that
// are linked into the program, before runtime threads start.
void register_timer_domain();
void register_audio_domain();
void register_input_domain();
void register_events_domain();

// Per-frontier trace (SK2_CHECKPOINT_TRACE): exclusive create, no header; frontier/marker lines and a footer written by
// close_trace after the guests are joined.
void open_trace(const std::filesystem::path& path); // throws std::runtime_error
void close_trace() noexcept;

// Normalized RDRAM hash over the configured extents (the eight bytes of each registered OSThread's host
// `context` pointer are skipped). Optional per-64 KiB chunk hashes of the first extent (at most 128).
std::uint64_t rdram_hash(RDRAM_ARG std::vector<std::uint64_t>* chunks = nullptr);
// Digest of one domain's current state; false if the domain is unknown or refuses.
bool domain_digest(RDRAM_ARG const char* name, std::uint64_t& digest);
// One number for the whole state at the current frontier, cheap enough to take while a session runs: the bytes rdram_hash
// covers, hashed with fast_hash instead of FNV, then the name and digest of every registered domain that is not listed in
// `excluded`. Two runs that agree in rdram_hash and in those domain digests agree in this number. False with the reason
// when a domain refuses (nothing is changed). Idle guest at a settled frontier.
bool state_digest(RDRAM_ARG const char* const* excluded, std::size_t excluded_count, std::uint64_t& digest, std::string& refusal);

// Slot ring for the rollback session (opt-in on top of checkpointing; the single legacy slot is unaffected). Idle guest at
// a settled frontier only, like every operation here. Frame f (= the `completed` counter at capture) lives in slot
// f % size; slots are preallocated and page-touched by configure() and reused in place afterwards (no allocation unless an
// extent grows: counted in Stats::regrows). A refusal is read-only and never destroys a slot that is still needed.
namespace ring {
struct Stats {
    std::size_t slots = 0;
    std::uint64_t slot_bytes = 0;
    std::uint64_t saves = 0, restores = 0, regrows = 0, invalidations = 0;
};
// 2..64 slots; once. `max_bytes` (0 = none) refuses a ring larger than the cap before anything is allocated.
bool configure(RDRAM_ARG std::size_t slots, std::uint64_t max_bytes, std::string& why);
void set_test_mutation(unsigned which) noexcept; // fixtures only; 1: restore leaves younger slots valid
bool configured() noexcept;
bool save(RDRAM_ARG std::uint64_t frame, std::string& refusal); // frame must be the current `completed`
bool valid(std::uint64_t frame) noexcept;                       // present and captured at exactly that frame
bool can_restore(RDRAM_ARG std::uint64_t frame, std::string& refusal); // the read-only validation phase of restore
bool restore(RDRAM_ARG std::uint64_t frame, std::string& refusal);     // invalidates every younger slot on success
void invalidate_after(std::uint64_t frame) noexcept;
Stats stats() noexcept;
} // namespace ring

} // namespace ultramodern::checkpoint
