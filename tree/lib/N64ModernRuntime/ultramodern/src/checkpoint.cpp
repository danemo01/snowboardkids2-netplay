#include "ultramodern/checkpoint.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/fast_hash.hpp"
#include "ultramodern/ultramodern.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <stdexcept>
#include <utility>

// See local design contract sk2-checkpoint-design.md (sections 1-3, 5). Everything here runs on the idle guest.
namespace ultramodern::checkpoint {
namespace step = ultramodern::frame_step;
namespace {

constexpr std::uint64_t fnv_basis = 14695981039346656037ull, fnv_prime = 1099511628211ull;
constexpr std::uint32_t guest_base = 0x80000000u;
constexpr std::uint32_t chunk_size = 0x10000u; // 64 KiB
constexpr std::size_t max_chunks = 128;

std::uint64_t fnv(std::uint64_t hash, const void* data, std::size_t size) noexcept {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t index = 0; index < size; ++index) hash = (hash ^ bytes[index]) * fnv_prime;
    return hash;
}

struct ThreadSnap {
    PTR(OSThread) thread = NULLPTR;
    std::int32_t id = 0;
    std::uint32_t entry = 0;
    const UltraThreadContext* context = nullptr;
    step::ParkKind kind = step::ParkKind::unknown;
    PTR(OSMesgQueue) queue = NULLPTR;
    std::uint32_t arg5 = 0, arg6 = 0, site = 0;
    bool deep = false, idle = false;
    std::vector<std::uint8_t> blob; // native thread context (recomp_context), possibly empty
};
struct DomainSnap {
    std::vector<std::uint8_t> blob;
    std::uint64_t digest = 0;
};
struct Slot {
    bool present = false;
    std::uint64_t completed = 0, logical_vis = 0, rdram_hash = 0, park_digest = 0;
    std::vector<Extent> extents;
    std::vector<std::vector<std::uint8_t>> memory;
    std::vector<std::uint64_t> chunks;
    std::vector<ThreadSnap> threads;
    std::vector<DomainSnap> domains;
};

Config config;
bool is_enabled = false;
std::vector<Domain> domains;
Slot slot;
// Rollback-session ring (ultramodern::checkpoint::ring): preallocated slots reused in place, indexed by completed % size.
std::vector<Slot> ring_slots;
std::uint64_t ring_saves = 0, ring_restores = 0, ring_regrows = 0, ring_invalidations = 0;
std::string failure_text;

// ---- trace ------------------------------------------------------------------------------------------------------
std::FILE* trace = nullptr;
std::uint64_t trace_frontiers = 0, trace_markers = 0;
// Last frontier reported to the Config::frontier callback / the trace; both see exactly the same sequence.
bool frontier_have_key = false;
std::uint64_t frontier_key[3]{};

const char* kind_name(step::ParkKind kind) noexcept {
    switch (kind) {
    case step::ParkKind::recv: return "recv";
    case step::ParkKind::send: return "send";
    case step::ParkKind::jam: return "jam";
    case step::ParkKind::admission: return "admission_waiter";
    case step::ParkKind::running: return "running";
    default: return "unknown";
    }
}
std::string site_text(const step::ParkedGuest& guest) {
    char text[64];
    if (guest.kind == step::ParkKind::running) return "running";
    if (guest.site) std::snprintf(text, sizeof text, "%08X", guest.site);
    else if (guest.kind == step::ParkKind::recv || guest.kind == step::ParkKind::send || guest.kind == step::ParkKind::jam)
        std::snprintf(text, sizeof text, "?%s:%08X", kind_name(guest.kind), static_cast<std::uint32_t>(guest.queue));
    else std::snprintf(text, sizeof text, "?%s", kind_name(guest.kind));
    return text;
}

// ---- hashing ----------------------------------------------------------------------------------------------------
std::vector<std::uint32_t> thread_masks() {
    std::vector<std::uint32_t> masks;
    for (const auto* context : step::thread_contexts())
        if (context && context->park.thread != NULLPTR)
            masks.push_back(static_cast<std::uint32_t>(context->park.thread) + static_cast<std::uint32_t>(offsetof(OSThread, context)));
    std::sort(masks.begin(), masks.end());
    return masks;
}
std::uint64_t hash_range(RDRAM_ARG std::uint32_t address, std::uint32_t size, const std::vector<std::uint32_t>& masks,
                         std::uint64_t hash) {
    std::uint32_t at = address;
    const std::uint32_t end = address + size;
    for (const auto mask : masks) {
        const std::uint32_t mask_end = mask + static_cast<std::uint32_t>(sizeof(UltraThreadContext*));
        if (mask_end <= at || mask >= end) continue;
        if (mask > at) hash = fnv(hash, rdram + (at - guest_base), mask - at);
        at = std::max(at, mask_end);
    }
    if (at < end) hash = fnv(hash, rdram + (at - guest_base), end - at);
    return hash;
}
std::uint64_t hash_extents(RDRAM_ARG const std::vector<Extent>& extents, std::vector<std::uint64_t>* chunks) {
    const auto masks = thread_masks();
    std::uint64_t hash = fnv_basis;
    for (const auto& extent : extents) hash = hash_range(PASS_RDRAM extent.address, extent.size, masks, hash);
    if (chunks) {
        chunks->clear();
        if (!extents.empty())
            for (std::uint32_t offset = 0; offset < extents[0].size && chunks->size() < max_chunks; offset += chunk_size)
                chunks->push_back(hash_range(PASS_RDRAM extents[0].address + offset,
                    std::min(chunk_size, extents[0].size - offset), masks, fnv_basis));
    }
    return hash;
}

// ---- domains ----------------------------------------------------------------------------------------------------
bool save_domain(RDRAM_ARG const Domain& domain, DomainSnap& out, std::string& refusal) {
    std::string why;
    if (!domain.save(PASS_RDRAM out.blob, why)) {
        refusal = std::string("domain ") + domain.name + " refused: " + why;
        return false;
    }
    out.digest = fnv(fnv_basis, out.blob.data(), out.blob.size());
    return true;
}

bool frame_step_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string& refusal) {
    const auto q = step::quiescence();
    if (q.permits) refusal = "nonempty frame-step state: permits";
    else if (q.polling) refusal = "nonempty frame-step state: polling";
    else if (q.outstanding) refusal = "nonempty frame-step state: outstanding";
    else if (q.ingress_pending) refusal = "nonempty frame-step state: ingress";
    else if (q.finish_requested) refusal = "nonempty frame-step state: finish_requested";
    if (!refusal.empty()) return false;
    BlobWriter writer(blob);
    const auto state = step::counters_get();
    writer.put(state.admitted); // field-wise: the struct has trailing padding
    writer.put(state.completed);
    writer.put(state.logical_vis);
    writer.put(state.logical_ticks);
    writer.put(state.task_serial);
    writer.put(state.admission_waiter);
    return true;
}
void frame_step_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    BlobReader reader(blob);
    step::CounterState state;
    if (reader.get(state.admitted) && reader.get(state.completed) && reader.get(state.logical_vis) &&
        reader.get(state.logical_ticks) && reader.get(state.task_serial) && reader.get(state.admission_waiter))
        step::counters_set(state);
}
[[noreturn]] void abort_restore(const std::string& reason);
bool queues_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) {
    step::message_state_save(blob);
    return true;
}
void queues_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    if (!step::message_state_restore(blob)) abort_restore("message state could not be restored");
}

// ---- validation -------------------------------------------------------------------------------------------------
std::string ids_of(const std::vector<step::ParkedGuest>& guests) {
    std::string text;
    for (const auto& guest : guests) text += (text.empty() ? "" : ",") + std::to_string(guest.id);
    return text;
}
std::string ids_of(const std::vector<ThreadSnap>& threads) {
    std::string text;
    for (const auto& thread : threads) text += (text.empty() ? "" : ",") + std::to_string(thread.id);
    return text;
}

// Scratch lists of parked guests. Checkpoint, ring save and restore all run on the idle guest, one at a time, and the ring
// does it every tick: the lists keep their capacity instead of allocating 512 entries per operation.
std::vector<step::ParkedGuest> scratch_guests, scratch_after, scratch_trace;
// Frame-step quiescence, one running coordinator, game preconditions. Read-only.
bool collect(RDRAM_ARG bool restore, std::vector<step::ParkedGuest>& guests, std::string& why) {
    const auto q = step::quiescence();
    if (q.stopped || q.continuous || !q.boundary_seen) { why = "not at a paused frontier"; return false; }
    if (q.permits) { why = "nonempty frame-step state: permits"; return false; }
    if (q.polling) { why = "nonempty frame-step state: polling"; return false; }
    if (q.outstanding) { why = "nonempty frame-step state: outstanding"; return false; }
    if (q.ingress_pending) { why = "nonempty frame-step state: ingress"; return false; }
    if (q.finish_requested) { why = "nonempty frame-step state: finish_requested"; return false; }
    if (!thread_queue_empty(PASS_RDRAM running_queue)) { why = "nonempty frame-step state: run queue"; return false; }
    guests.assign(512, step::ParkedGuest{});
    guests.resize(step::parked_guests(PASS_RDRAM guests.data(), guests.size()));
    std::size_t running = 0;
    for (const auto& guest : guests) if (guest.kind == step::ParkKind::running) {
        ++running;
        if (guest.thread != this_thread()) { why = "the running coordinator is not the idle guest"; return false; }
    }
    if (running != 1) { why = "exactly one running coordinator is required"; return false; }
    if (config.validate && !config.validate(PASS_RDRAM restore, why)) return false;
    return true;
}

bool whitelisted(RDRAM_ARG const std::vector<step::ParkedGuest>& guests, std::string& why) {
    for (const auto& guest : guests) {
        if (guest.kind == step::ParkKind::running) continue;
        const auto* context = TO_PTR(OSThread, guest.thread)->context;
        if (guest.kind == step::ParkKind::unknown) {
            why = "thread " + std::to_string(guest.id) + " kind unknown is not a parked flat thread";
            return false;
        }
        if (guest.kind == step::ParkKind::jam || !guest.site || guest.deep || !context ||
            !config.site_allowed(context->park.entry, guest.site)) {
            why = "thread " + std::to_string(guest.id) + " parked at non-whitelisted site " + site_text(guest);
            return false;
        }
        if (guest.check != step::ParkCheck::confirmed) {
            why = "thread " + std::to_string(guest.id) + " park not verified (RDRAM chain/admission waiter disagrees)";
            return false;
        }
    }
    return true;
}

std::uint64_t park_digest(const std::vector<step::ParkedGuest>& guests) {
    std::uint64_t hash = fnv_basis;
    for (const auto& guest : guests) {
        const std::int32_t words[] = {guest.id, guest.thread, static_cast<std::int32_t>(guest.kind), guest.queue,
            static_cast<std::int32_t>(guest.arg5), static_cast<std::int32_t>(guest.arg6),
            static_cast<std::int32_t>(guest.site), guest.deep ? 1 : 0, static_cast<std::int32_t>(guest.check)};
        hash = fnv(hash, words, sizeof words);
    }
    return hash;
}

// Extents must be page aligned and inside the mapped RDRAM: memcpy, zero-fill and hashing index rdram with them, and the
// verify scan below treats a page as covered only when it lies wholly inside one extent, so an unaligned extent would
// otherwise leave a partially covered page unchecked.
bool check_extents(const std::vector<Extent>& extents, std::string& why) {
    constexpr std::uint32_t page = 0x1000;
    for (const auto& extent : extents) {
        char text[112];
        if ((extent.address | extent.size) & (page - 1)) {
            std::snprintf(text, sizeof text, "extents must be page aligned (extent at 0x%08X, size 0x%X)", extent.address, extent.size);
            why = text;
            return false;
        }
        if (extent.address < guest_base ||
            (config.address_limit && std::uint64_t(extent.address) + extent.size > std::uint64_t(guest_base) + config.address_limit)) {
            std::snprintf(text, sizeof text, "extent at 0x%08X, size 0x%X lies outside RDRAM", extent.address, extent.size);
            why = text;
            return false;
        }
    }
    return true;
}

bool scan_outside(RDRAM_ARG const std::vector<Extent>& extents, std::uint32_t limit, std::uint32_t& bad) {
    constexpr std::uint32_t page = 0x1000;
    for (std::uint32_t at = 0; at < limit; at += page) {
        const std::uint32_t address = guest_base + at;
        bool covered = false;
        for (const auto& extent : extents)
            if (address >= extent.address && std::uint64_t(address) + page <= std::uint64_t(extent.address) + extent.size) covered = true;
        if (covered) continue;
        const auto* words = reinterpret_cast<const std::uint64_t*>(rdram + at);
        for (std::uint32_t index = 0; index < page / 8; ++index) if (words[index]) { bad = address; return false; }
    }
    return true;
}

// ---- status / trace output --------------------------------------------------------------------------------------
void set_status(const char* last, const std::string& error, const std::vector<std::string>* diff, bool saved, bool restored) {
    auto status = step::checkpoint_status();
    ++status.operations;
    status.last = last;
    status.error = error;
    status.diff = diff ? *diff : std::vector<std::string>{};
    if (slot.present) {
        status.present = true;
        status.completed = slot.completed;
        status.logical_vis = slot.logical_vis;
        status.rdram_hash = slot.rdram_hash;
    }
    if (saved) ++status.saves;
    if (restored) ++status.restores;
    step::set_checkpoint_status(status);
}

void trace_marker(const char* event, std::uint64_t completed, std::uint64_t vis) {
    if (!trace) return;
    std::fprintf(trace, "{\"type\":\"marker\",\"event\":\"%s\",\"completed\":%llu,\"logical_vis\":%llu}\n", event,
        static_cast<unsigned long long>(completed), static_cast<unsigned long long>(vis));
    std::fflush(trace);
    ++trace_markers;
}

// The trace's frontier line (no-op without a trace).
void write_trace_frontier(RDRAM_ARG const step::CounterState& counters) {
    if (!trace) return;
    std::vector<std::uint64_t> chunks;
    const auto extents = config.extents(PASS_RDRAM1);
    const auto hash = hash_extents(PASS_RDRAM extents, &chunks);
    std::string line = "{\"type\":\"frontier\",\"completed\":" + std::to_string(counters.completed) +
        ",\"logical_vis\":" + std::to_string(counters.logical_vis);
    char text[32];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(hash));
    line += std::string(",\"rdram_hash\":\"") + text + "\",\"chunks\":[";
    for (std::size_t index = 0; index < max_chunks; ++index) { // exactly 128 entries; unused entries are zero
        std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(index < chunks.size() ? chunks[index] : 0));
        line += (index ? ",\"" : "\"") + std::string(text) + "\"";
    }
    line += "],\"domains\":{";
    bool first = true;
    for (const auto& domain : domains) {
        DomainSnap snap;
        std::string why;
        const bool ok = save_domain(PASS_RDRAM domain, snap, why);
        std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(snap.digest));
        if (!ok) std::snprintf(text, sizeof text, "%016llx", 0ull); // a refusal at a frontier would be a bug; shown as zero
        line += std::string(first ? "\"" : ",\"") + domain.name + "\":\"" + text + "\"";
        first = false;
    }
    auto& guests = scratch_trace; // reused: the ring saves (and traces) every tick
    guests.assign(512, step::ParkedGuest{});
    guests.resize(step::parked_guests(PASS_RDRAM guests.data(), guests.size()));
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(park_digest(guests)));
    line += std::string("},\"park_digest\":\"") + text + "\"}\n";
    std::fwrite(line.data(), 1, line.size(), trace);
    std::fflush(trace);
    ++trace_frontiers;
}

// Idle's settle hook and do_checkpoint: one report per distinct (admitted, completed, logical_vis), to the frontier
// callback first (the determinism log) and then to the trace, whether or not either is open.
void settle_frontier(RDRAM_ARG1) {
    const auto counters = step::counters_get();
    const std::uint64_t key[3] = {counters.admitted, counters.completed, counters.logical_vis};
    if (frontier_have_key && std::equal(key, key + 3, frontier_key)) return;
    std::copy(key, key + 3, frontier_key);
    frontier_have_key = true;
    if (config.frontier) config.frontier(PASS_RDRAM counters.completed, counters.logical_vis);
    write_trace_frontier(PASS_RDRAM counters);
}

// End of a restore: the restored frontier goes to the trace unconditionally (its callback call was made next to the
// restore marker) and becomes the dedupe key, so the settle that follows the operation reports nothing more.
void restored_frontier(RDRAM_ARG1) {
    const auto counters = step::counters_get();
    const std::uint64_t key[3] = {counters.admitted, counters.completed, counters.logical_vis};
    std::copy(key, key + 3, frontier_key);
    frontier_have_key = true;
    write_trace_frontier(PASS_RDRAM counters);
}

void on_frontier(RDRAM_ARG1) { settle_frontier(PASS_RDRAM1); }

[[noreturn]] void abort_restore(const std::string& reason) {
    failure_text = "restore failed: " + reason;
    set_status("failed", failure_text, nullptr, false, false);
    step::fail(failure_text.c_str());
}

// ---- timing (SK2_CHECKPOINT_TIMING): measurement only; with no file open every clock read is 0 and nothing is emitted ----
std::uint64_t op_counter = 0;
struct Lap {
    std::uint64_t last = step::timing::now();
    void to(std::uint64_t& phase) {
        const auto now = step::timing::now();
        phase += now - last;
        last = now;
    }
};
void put(std::string& line, const char* key, std::uint64_t value) {
    line += ",\"";
    line += key;
    line += "\":";
    line += std::to_string(value);
}
struct CheckpointTiming {
    std::uint64_t validation = 0, domain_save = 0, extent_check = 0, verify_extent = 0, thread_save = 0, memcpy_ns = 0,
                  memcpy_bytes = 0, hash = 0, log = 0;
};
void emit_checkpoint_timing(bool saved, std::uint64_t total, const CheckpointTiming& t) {
    std::string line = "{\"type\":\"checkpoint\",\"op\":" + std::to_string(++op_counter) + ",\"completed\":" +
        std::to_string(step::counters_get().completed) + ",\"result\":\"" + (saved ? "saved" : "refused") +
        "\",\"lean\":" + (config.lean ? "true" : "false");
    put(line, "total_ns", total);
    put(line, "validation_ns", t.validation);
    put(line, "domain_save_ns", t.domain_save);
    put(line, "extent_check_ns", t.extent_check);
    put(line, "verify_extent_ns", t.verify_extent);
    put(line, "thread_save_ns", t.thread_save);
    put(line, "memcpy_ns", t.memcpy_ns);
    put(line, "memcpy_bytes", t.memcpy_bytes);
    put(line, "hash_ns", t.hash);
    put(line, "log_ns", t.log);
    step::timing::write(line + "}");
}

// ---- checkpoint -------------------------------------------------------------------------------------------------
// Captures the current frontier into `next`: a fresh Slot (legacy single slot) or a ring slot whose buffers are reused in
// place (`reuse`). A refusal by the read-only validation above leaves `next` exactly as it was; once capture starts overwriting
// a reused slot it is marked not present, so a refusal after that point can never leave a half-written slot restorable.
bool capture_into(RDRAM_ARG Slot& next, bool reuse, std::string& refusal, CheckpointTiming& timing, Lap& lap) {
    auto& guests = scratch_guests;
    if (!collect(PASS_RDRAM false, guests, refusal) || !whitelisted(PASS_RDRAM guests, refusal)) return false;
    lap.to(timing.validation);
    if (reuse) next.present = false;
    next.domains.resize(domains.size());
    for (std::size_t index = 0; index < domains.size(); ++index)
        if (!save_domain(PASS_RDRAM domains[index], next.domains[index], refusal)) return false;
    lap.to(timing.domain_save);
    next.extents = config.extents(PASS_RDRAM1);
    if (!check_extents(next.extents, refusal)) return false;
    lap.to(timing.extent_check);
    if (config.verify_extent && config.address_limit) {
        std::uint32_t bad = 0;
        if (!scan_outside(PASS_RDRAM next.extents, config.address_limit, bad)) {
            char text[80];
            std::snprintf(text, sizeof text, "RDRAM written outside captured extent at 0x%08X", bad);
            refusal = text;
            return false;
        }
        lap.to(timing.verify_extent);
    }
    next.threads.resize(guests.size());
    for (std::size_t index = 0; index < guests.size(); ++index) {
        const auto& guest = guests[index];
        auto& snap = next.threads[index];
        snap.thread = guest.thread;
        snap.id = guest.id;
        const auto* context = TO_PTR(OSThread, guest.thread)->context;
        snap.context = context;
        snap.entry = context ? context->park.entry : 0;
        snap.kind = guest.kind;
        snap.queue = guest.queue;
        snap.arg5 = guest.arg5;
        snap.arg6 = guest.arg6;
        snap.site = guest.site;
        snap.deep = guest.deep;
        snap.idle = guest.kind == step::ParkKind::running;
        snap.blob.clear();
        if (config.thread_save && !config.thread_save(guest.thread, snap.blob)) {
            refusal = "thread " + std::to_string(guest.id) + " has no registered native context";
            return false;
        }
    }
    lap.to(timing.thread_save);
    if (next.memory.size() != next.extents.size()) {
        if (reuse) ++ring_regrows; // a new extent (the heap appeared): one allocation, counted
        next.memory.resize(next.extents.size());
    }
    for (std::size_t index = 0; index < next.extents.size(); ++index) {
        const auto& extent = next.extents[index];
        auto& buffer = next.memory[index];
        if (reuse && buffer.capacity() < extent.size) ++ring_regrows;
        const auto* from = rdram + (extent.address - guest_base);
        buffer.assign(from, from + extent.size); // reuses the capacity of a ring slot: no allocation after warm-up
        timing.memcpy_bytes += extent.size;
    }
    lap.to(timing.memcpy_ns);
    const auto counters = step::counters_get();
    next.completed = counters.completed;
    next.logical_vis = counters.logical_vis;
    next.rdram_hash = 0;
    next.chunks.clear();
    if (!config.lean) next.rdram_hash = hash_extents(PASS_RDRAM next.extents, &next.chunks); // lean: slot hash 0, no chunks
    next.park_digest = park_digest(guests);
    next.present = true;
    lap.to(timing.hash);
    return true;
}
// The checkpointed frontier is reported before its marker (normally it already was, at its settle: the dedupe makes
// this a no-op), so the frontier callback and the trace both see: frontier(F), checkpoint(F). Pass A is what follows.
void announce_checkpoint(RDRAM_ARG const Slot& saved, Lap& lap, CheckpointTiming& timing) {
    settle_frontier(PASS_RDRAM1);
    if (config.marker) config.marker(PASS_RDRAM "checkpoint", saved.completed, saved.logical_vis);
    trace_marker("checkpoint", saved.completed, saved.logical_vis);
    lap.to(timing.log);
}
bool do_checkpoint_impl(RDRAM_ARG std::string& refusal, CheckpointTiming& timing) {
    Lap lap;
    Slot next;
    if (!capture_into(PASS_RDRAM next, false, refusal, timing, lap)) return false;
    slot = std::move(next); // releases the previous slot's memory
    lap.to(timing.memcpy_ns);
    announce_checkpoint(PASS_RDRAM slot, lap, timing);
    return true;
}
bool do_checkpoint(RDRAM_ARG std::string& refusal) {
    CheckpointTiming timing;
    const auto start = step::timing::now();
    const bool saved = do_checkpoint_impl(PASS_RDRAM refusal, timing);
    if (start) emit_checkpoint_timing(saved, step::timing::now() - start, timing);
    return saved;
}

// ---- restore ----------------------------------------------------------------------------------------------------
// Returns the number of bytes it zeroed.
std::uint64_t zero_uncovered(RDRAM_ARG const std::vector<Extent>& now, const std::vector<Extent>& saved) {
    std::uint64_t zeroed = 0;
    for (const auto& extent : now) {
        const std::uint64_t end = std::uint64_t(extent.address) + extent.size;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> covered;
        for (const auto& s : saved) {
            const auto lo = std::max<std::uint64_t>(extent.address, s.address);
            const auto hi = std::min<std::uint64_t>(end, std::uint64_t(s.address) + s.size);
            if (lo < hi) covered.emplace_back(lo, hi);
        }
        std::sort(covered.begin(), covered.end());
        std::uint64_t at = extent.address;
        for (const auto& [lo, hi] : covered) {
            if (lo > at) { std::memset(rdram + (at - guest_base), 0, lo - at); zeroed += lo - at; }
            at = std::max(at, hi);
        }
        if (at < end) { std::memset(rdram + (at - guest_base), 0, end - at); zeroed += end - at; }
    }
    return zeroed;
}

struct VerifyTiming { std::uint64_t domain = 0, hash = 0, park = 0; };
bool do_verify(RDRAM_ARG std::string& refusal, std::vector<std::string>& diff) {
    if (!slot.present) { refusal = "no checkpoint"; return false; }
    if (config.lean) { refusal = "verify-only is unavailable in lean mode (it compares RDRAM hashes)"; return false; }
    const auto start = step::timing::now();
    VerifyTiming timing;
    Lap lap;
    std::vector<step::ParkedGuest> guests(512);
    guests.resize(step::parked_guests(PASS_RDRAM guests.data(), guests.size()));
    for (std::size_t index = 0; index < domains.size() && index < slot.domains.size(); ++index) {
        DomainSnap now;
        std::string why;
        if (!save_domain(PASS_RDRAM domains[index], now, why)) diff.push_back(std::string(domains[index].name) + " (refused)");
        else if (now.digest != slot.domains[index].digest) diff.push_back(domains[index].name);
    }
    lap.to(timing.domain);
    if (hash_extents(PASS_RDRAM slot.extents, nullptr) != slot.rdram_hash) diff.push_back("rdram");
    lap.to(timing.hash);
    if (park_digest(guests) != slot.park_digest) diff.push_back("threads");
    lap.to(timing.park);
    if (start) {
        std::string line = "{\"type\":\"verify\",\"op\":" + std::to_string(++op_counter) + ",\"completed\":" +
            std::to_string(step::counters_get().completed) + ",\"result\":\"verified\",\"lean\":false";
        put(line, "total_ns", step::timing::now() - start);
        put(line, "domain_ns", timing.domain);
        put(line, "hash_ns", timing.hash);
        put(line, "park_ns", timing.park);
        step::timing::write(line + "}");
    }
    return true;
}

struct RestoreTiming {
    std::uint64_t validation = 0, marker = 0, memcpy_ns = 0, memcpy_bytes = 0, zero_ns = 0, zero_bytes = 0, domain_restore = 0,
                  thread_rewind = 0, verify_park = 0, verify_domain = 0, verify_hash = 0, log = 0;
    std::vector<std::pair<std::int32_t, std::uint64_t>> threads;
};
void emit_restore_timing(bool restored, std::uint64_t total, const RestoreTiming& t) {
    std::string line = "{\"type\":\"restore\",\"op\":" + std::to_string(++op_counter) + ",\"completed\":" +
        std::to_string(step::counters_get().completed) + ",\"result\":\"" + (restored ? "restored" : "refused") +
        "\",\"lean\":" + (config.lean ? "true" : "false");
    put(line, "total_ns", total);
    put(line, "validation_ns", t.validation);
    put(line, "marker_ns", t.marker);
    put(line, "memcpy_ns", t.memcpy_ns);
    put(line, "memcpy_bytes", t.memcpy_bytes);
    put(line, "zero_ns", t.zero_ns);
    put(line, "zero_bytes", t.zero_bytes);
    put(line, "domain_restore_ns", t.domain_restore);
    put(line, "thread_rewind_ns", t.thread_rewind);
    line += ",\"threads\":[";
    for (std::size_t index = 0; index < t.threads.size(); ++index) {
        if (index) line += ',';
        line += "{\"id\":" + std::to_string(t.threads[index].first) + ",\"ns\":" + std::to_string(t.threads[index].second) + "}";
    }
    line += "]";
    put(line, "verify_park_ns", t.verify_park);
    put(line, "verify_domain_ns", t.verify_domain);
    put(line, "verify_hash_ns", t.verify_hash);
    put(line, "log_ns", t.log);
    step::timing::write(line + "}");
}

// `slot` (the parameter) shadows the legacy single slot so a ring slot restores through the same body. `dry_run` stops after
// the read-only validation phase: a restore that would be refused is refused, one that would succeed changes nothing.
bool do_restore_impl(RDRAM_ARG const Slot& slot, std::string& refusal, RestoreTiming& timing, bool dry_run = false) {
    if (!slot.present) { refusal = "no checkpoint"; return false; }
    Lap lap;
    // V: read-only validation. Any failure here is a refusal and nothing has changed.
    auto& guests = scratch_guests;
    if (!collect(PASS_RDRAM true, guests, refusal)) return false;
    if (guests.size() != slot.threads.size()) {
        refusal = "thread set differs: " + ids_of(guests) + " vs " + ids_of(slot.threads);
        return false;
    }
    for (std::size_t index = 0; index < guests.size(); ++index) {
        const auto& g = guests[index];
        const auto& s = slot.threads[index];
        if (g.id != s.id || g.thread != s.thread) {
            refusal = "thread set differs: " + ids_of(guests) + " vs " + ids_of(slot.threads);
            return false;
        }
        const auto* context = TO_PTR(OSThread, g.thread)->context;
        if (context != s.context || (context && context->park.entry != s.entry)) {
            refusal = "thread " + std::to_string(g.id) + " context pointer differs (thread recreated)";
            return false;
        }
        if (!s.idle && context->running.availableApprox() != 0) {
            refusal = "thread " + std::to_string(g.id) + " has a pending baton signal";
            return false;
        }
    }
    for (std::size_t index = 0; index < domains.size() && index < slot.domains.size(); ++index) {
        if (domains[index].check && !domains[index].check(PASS_RDRAM slot.domains[index].blob, refusal)) {
            refusal = std::string("domain ") + domains[index].name + " refused: " + refusal;
            return false;
        }
    }
    for (const auto& s : slot.threads) if (s.idle) {
        std::vector<std::uint8_t> blob;
        if (config.thread_save && (!config.thread_save(s.thread, blob) || blob != s.blob)) {
            refusal = "idle context differs from the checkpoint";
            return false;
        }
    }
    // The extents the restore overwrites and zero-fills are the current ones (a heap may have grown since the capture).
    const auto now_extents = config.extents(PASS_RDRAM1);
    if (!check_extents(now_extents, refusal)) return false;
    lap.to(timing.validation);
    if (dry_run) return true;
    // M: the first mutation. From here every failure is fatal.
    step::set_restore_idle(this_thread());
    // restore marker, then the restored frontier, adjacent: nothing can be reported in between.
    if (config.marker) config.marker(PASS_RDRAM "restore", slot.completed, slot.logical_vis);
    if (config.frontier) config.frontier(PASS_RDRAM slot.completed, slot.logical_vis);
    trace_marker("restore", slot.completed, slot.logical_vis);
    lap.to(timing.marker);
    for (std::size_t index = 0; index < slot.extents.size(); ++index) {
        std::memcpy(rdram + (slot.extents[index].address - guest_base), slot.memory[index].data(), slot.extents[index].size);
        timing.memcpy_bytes += slot.extents[index].size;
    }
    lap.to(timing.memcpy_ns);
    timing.zero_bytes = zero_uncovered(PASS_RDRAM now_extents, slot.extents);
    lap.to(timing.zero_ns);
    for (std::size_t index = 0; index < domains.size() && index < slot.domains.size(); ++index)
        domains[index].restore(PASS_RDRAM slot.domains[index].blob);
    lap.to(timing.domain_restore);
    for (const auto& s : slot.threads) {
        if (s.idle) continue;
        const auto thread_start = step::timing::now();
        auto* context = const_cast<UltraThreadContext*>(s.context);
        context->restore_site = s.site;
        if (config.thread_stage) config.thread_stage(s.thread, s.blob);
        context->rewind.store(true, std::memory_order_release);
        if (!resume_thread_and_wait_for(PASS_RDRAM TO_PTR(OSThread, s.thread), std::int64_t(config.watchdog_ms) * 1000))
            abort_restore("thread " + std::to_string(s.id) + " did not re-park (dispatch hook missing?)");
        if (context->rewind.load(std::memory_order_acquire))
            abort_restore("thread " + std::to_string(s.id) + " did not unwind");
        if (thread_start) timing.threads.emplace_back(s.id, step::timing::now() - thread_start);
    }
    lap.to(timing.thread_rewind);
    // Verification before any guest can run again.
    auto& after = scratch_after;
    after.assign(512, step::ParkedGuest{});
    after.resize(step::parked_guests(PASS_RDRAM after.data(), after.size()));
    if (after.size() != slot.threads.size()) abort_restore("thread set changed during restore");
    for (std::size_t index = 0; index < after.size(); ++index) {
        const auto& g = after[index];
        const auto& s = slot.threads[index];
        if (s.idle) continue;
        if (g.kind != s.kind || g.queue != s.queue || g.arg5 != s.arg5 || g.arg6 != s.arg6 || g.site != s.site ||
            g.deep != s.deep || g.check != step::ParkCheck::confirmed)
            abort_restore("thread " + std::to_string(s.id) + " park differs from the checkpoint (" + site_text(g) + ")");
        if (s.context->running.availableApprox() != 0) abort_restore("thread " + std::to_string(s.id) + " has a pending baton signal");
    }
    if (!thread_queue_empty(PASS_RDRAM running_queue)) abort_restore("run queue not empty after restore");
    lap.to(timing.verify_park);
    for (std::size_t index = 0; index < domains.size() && index < slot.domains.size(); ++index) {
        DomainSnap now;
        std::string why;
        if (!save_domain(PASS_RDRAM domains[index], now, why) || now.digest != slot.domains[index].digest)
            abort_restore(std::string("domain ") + domains[index].name + " differs after restore");
    }
    lap.to(timing.verify_domain);
    if (!config.lean) { // lean: the RDRAM hash comparison is the one verification skipped
        std::vector<std::uint64_t> chunks;
        if (hash_extents(PASS_RDRAM slot.extents, &chunks) != slot.rdram_hash) {
            std::size_t bad = 0;
            while (bad < chunks.size() && bad < slot.chunks.size() && chunks[bad] == slot.chunks[bad]) ++bad;
            abort_restore("RDRAM hash differs after restore (first differing 64 KiB chunk " + std::to_string(bad) + ")");
        }
        lap.to(timing.verify_hash);
    }
    restored_frontier(PASS_RDRAM1);
    lap.to(timing.log);
    return true;
}
bool do_restore(RDRAM_ARG std::string& refusal) {
    RestoreTiming timing;
    const auto start = step::timing::now();
    const bool restored = do_restore_impl(PASS_RDRAM slot, refusal, timing);
    if (start) emit_restore_timing(restored, step::timing::now() - start, timing);
    return restored;
}

void handle_operation(RDRAM_ARG std::uint8_t operation) {
    std::string refusal;
    std::vector<std::string> diff;
    switch (operation) {
    case step::operation_checkpoint:
        if (do_checkpoint(PASS_RDRAM refusal)) set_status("saved", "", nullptr, true, false);
        else set_status("refused", "checkpoint refused: " + refusal, nullptr, false, false);
        break;
    case step::operation_restore:
        if (do_restore(PASS_RDRAM refusal)) set_status("restored", "", nullptr, false, true);
        else set_status("refused", "restore refused: " + refusal, nullptr, false, false);
        break;
    default:
        if (do_verify(PASS_RDRAM refusal, diff)) set_status("verified", "", &diff, false, false);
        else set_status("refused", "restore refused: " + refusal, nullptr, false, false);
        break;
    }
}

} // namespace

void register_domain(const Domain& domain) {
    if (!domain.name || !domain.save || !domain.restore) throw std::runtime_error("checkpoint domain needs a name, save and restore");
    domains.push_back(domain);
}

void enable(const Config& value) {
    if (!step::enabled()) throw std::runtime_error("checkpointing requires frame stepping");
    if (is_enabled) throw std::runtime_error("checkpointing already enabled");
    if (!value.extents || !value.site_allowed) throw std::runtime_error("checkpoint config needs extents and site_allowed");
    config = value;
    register_domain({"frame_step", frame_step_save, frame_step_restore, nullptr});
    register_domain({"message_queues", queues_save, queues_restore, nullptr});
    step::set_park_tracking(true);
    step::set_operation_handler(handle_operation);
    step::set_frontier_hook(on_frontier); // also without a trace: the frontier callback needs every distinct settle
    is_enabled = true;
}
bool enabled() noexcept { return is_enabled; }
bool lean() noexcept { return is_enabled && config.lean; }

void open_trace(const std::filesystem::path& path) {
    if (!is_enabled) throw std::runtime_error("checkpoint trace requires checkpointing");
    if (config.lean) throw std::runtime_error("checkpoint trace is incompatible with lean mode");
    if (trace) throw std::runtime_error("checkpoint trace already open");
#ifdef _WIN32
    trace = _wfopen(path.c_str(), L"wbx");
#else
    trace = std::fopen(path.c_str(), "wbx");
#endif
    if (!trace) throw std::runtime_error("checkpoint trace exclusive creation failed: " + path.string());
    std::fflush(trace);
    // (the frontier hook is installed by enable())
}
void close_trace() noexcept {
    if (!trace) return;
    std::fprintf(trace, "{\"type\":\"end\",\"frontiers\":%llu,\"markers\":%llu}\n",
        static_cast<unsigned long long>(trace_frontiers), static_cast<unsigned long long>(trace_markers));
    std::fclose(trace);
    trace = nullptr;
}

std::uint64_t rdram_hash(RDRAM_ARG std::vector<std::uint64_t>* chunks) {
    return hash_extents(PASS_RDRAM config.extents(PASS_RDRAM1), chunks);
}
bool domain_digest(RDRAM_ARG const char* name, std::uint64_t& digest) {
    for (const auto& domain : domains) if (std::string(domain.name) == name) {
        DomainSnap snap;
        std::string why;
        if (!save_domain(PASS_RDRAM domain, snap, why)) return false;
        digest = snap.digest;
        return true;
    }
    return false;
}
bool state_digest(RDRAM_ARG const char* const* excluded, std::size_t excluded_count, std::uint64_t& digest, std::string& refusal) {
    const auto extents = config.extents(PASS_RDRAM1);
    const auto masks = thread_masks();
    std::uint64_t hash = 0x534B325354415445ull;
    for (const auto& extent : extents) {
        // The same bytes as hash_range: the extent without the host `context` pointer of every registered thread.
        const std::uint32_t bounds[2] = {extent.address, extent.size};
        hash = fast_hash(bounds, sizeof bounds, hash);
        std::uint32_t at = extent.address;
        const std::uint32_t end = extent.address + extent.size;
        for (const auto mask : masks) {
            const std::uint32_t mask_end = mask + static_cast<std::uint32_t>(sizeof(UltraThreadContext*));
            if (mask_end <= at || mask >= end) continue;
            if (mask > at) hash = fast_hash(rdram + (at - guest_base), mask - at, hash);
            at = std::max(at, mask_end);
        }
        if (at < end) hash = fast_hash(rdram + (at - guest_base), end - at, hash);
    }
    for (const auto& domain : domains) {
        bool skip = false;
        for (std::size_t index = 0; index < excluded_count; ++index) skip = skip || std::strcmp(domain.name, excluded[index]) == 0;
        if (skip) continue;
        DomainSnap snap;
        if (!save_domain(PASS_RDRAM domain, snap, refusal)) return false;
        hash = fast_hash(domain.name, std::strlen(domain.name), hash);
        hash = fast_hash(&snap.digest, sizeof snap.digest, hash);
    }
    digest = hash;
    return true;
}

// ---- slot ring (rollback session) -------------------------------------------------------------------------------
// Everything here runs on the idle guest at a settled frontier, like the operations above. A slot is identified by the
// `completed` counter it was captured at; frame f lives in ring_slots[f % size]. Saving f overwrites the slot of
// f - size (out of the window by construction) or the invalidated slot of f itself, so a refused save never destroys a
// slot that is still needed.
namespace ring {
namespace { unsigned test_mutation = 0; std::uint64_t ring_slot_bytes = 0; }
void set_test_mutation(unsigned which) noexcept { test_mutation = which; }
bool configure(RDRAM_ARG std::size_t slots, std::uint64_t max_bytes, std::string& why) {
    if (!is_enabled) { why = "checkpointing is not enabled"; return false; }
    if (slots < 2 || slots > 64) { why = "ring size must be 2..64 slots"; return false; }
    if (!ring_slots.empty()) { why = "ring already configured"; return false; }
    const auto extents = config.extents(PASS_RDRAM1);
    if (!check_extents(extents, why)) return false;
    std::uint64_t slot_bytes = 0;
    for (const auto& extent : extents) slot_bytes += extent.size;
    if (max_bytes != 0 && slot_bytes * slots > max_bytes) {
        why = "a ring of " + std::to_string(slots) + " slots needs " + std::to_string(slot_bytes * slots >> 10) +
              " KiB, above the cap of " + std::to_string(max_bytes >> 10) + " KiB";
        return false;
    }
    ring_slot_bytes = slot_bytes;
    scratch_guests.reserve(512); // every per-tick allocation happens here, once
    scratch_after.reserve(512);
    scratch_trace.reserve(512);
    ring_slots.resize(slots);
    for (auto& s : ring_slots) {
        s.extents = extents;
        s.memory.resize(extents.size());
        for (std::size_t index = 0; index < extents.size(); ++index) {
            s.memory[index].reserve(extents[index].size + extents[index].size / 4); // headroom: the heap extent grows
            s.memory[index].assign(extents[index].size, 0); // touch every page now, not in the middle of a tick
        }
    }
    return true;
}
bool configured() noexcept { return !ring_slots.empty(); }
bool save(RDRAM_ARG std::uint64_t frame, std::string& refusal) {
    if (ring_slots.empty()) { refusal = "ring not configured"; return false; }
    if (step::counters_get().completed != frame) { refusal = "ring save for a frame that is not the current frontier"; return false; }
    Slot& target = ring_slots[frame % ring_slots.size()];
    CheckpointTiming timing;
    const auto start = step::timing::now();
    Lap lap;
    const bool saved = capture_into(PASS_RDRAM target, true, refusal, timing, lap);
    if (saved) {
        announce_checkpoint(PASS_RDRAM target, lap, timing);
        ++ring_saves;
    }
    if (start) emit_checkpoint_timing(saved, step::timing::now() - start, timing);
    return saved;
}
const char* slot_missing = "no ring slot for that frame";
bool valid(std::uint64_t frame) noexcept {
    if (ring_slots.empty()) return false;
    const Slot& s = ring_slots[frame % ring_slots.size()];
    return s.present && s.completed == frame;
}
bool can_restore(RDRAM_ARG std::uint64_t frame, std::string& refusal) {
    if (!valid(frame)) { refusal = slot_missing; return false; }
    RestoreTiming timing;
    return do_restore_impl(PASS_RDRAM ring_slots[frame % ring_slots.size()], refusal, timing, true);
}
bool restore(RDRAM_ARG std::uint64_t frame, std::string& refusal) {
    if (!valid(frame)) { refusal = slot_missing; return false; }
    RestoreTiming timing;
    const auto start = step::timing::now();
    const bool restored = do_restore_impl(PASS_RDRAM ring_slots[frame % ring_slots.size()], refusal, timing);
    if (start) emit_restore_timing(restored, step::timing::now() - start, timing);
    if (restored) {
        ++ring_restores;
        if (test_mutation != 1) invalidate_after(frame); // the timeline changed: a younger slot is stale and must never be restorable
    }
    return restored;
}
void invalidate_after(std::uint64_t frame) noexcept {
    for (auto& s : ring_slots)
        if (s.present && s.completed > frame) { s.present = false; ++ring_invalidations; }
}
Stats stats() noexcept {
    Stats result;
    result.slots = ring_slots.size();
    result.slot_bytes = ring_slot_bytes;
    result.saves = ring_saves;
    result.restores = ring_restores;
    result.regrows = ring_regrows;
    result.invalidations = ring_invalidations;
    return result;
}
} // namespace ring

} // namespace ultramodern::checkpoint
