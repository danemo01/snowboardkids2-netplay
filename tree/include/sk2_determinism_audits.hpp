#pragma once

#include <array>
#include <cstdint>
#include <variant>

namespace sk2::determinism {
enum class AuditPhase : std::uint8_t { boot, pre_input, post_input };
// `restore`, `frontier` and `checkpoint` are diagnostic boundary records of a checkpointed run, written only through
// record_restore / record_frontier / record_checkpoint (never record_audit).
enum class AuditKind : std::uint8_t { input_before, input_after, delivery, restore, frontier, checkpoint };
struct AuditPad {
    std::uint16_t buttons = 0;
    std::int8_t x = 0, y = 0;
    std::uint8_t error = 0;
};
struct AuditDerived {
    std::int8_t x = 0, y = 0;
    std::uint32_t held = 0, previous = 0, pressed = 0, repeated = 0;
    std::uint8_t repeat_count = 0;
};
struct InputAudit {
    bool fresh = false;
    std::uint8_t present_mask = 0, connected_mask = 0;
    std::array<AuditPad, 4> pads{};
    std::array<AuditDerived, 4> derived{};
    bool physical_fresh = false;
    std::uint8_t physical_pending = 0;
    std::uint16_t physical_index = 0;
};
struct DeliveryAudit {
    std::uint8_t source = 255, producer_role = 0;
    std::int32_t producer_thread = 0;
    std::uint64_t producer_generation = 0, request = 0, correlation = 0;
    std::uint32_t attempt = 0, queue = 0;
    std::uint64_t enqueued_generation = 0, queue_generation = 0;
    std::uint32_t message = 0;
    bool jam = false, requeue = false;
    std::uint8_t outcome = 0, context = 0;
    std::int32_t consumer_thread = 0;
    std::uint64_t consumer_generation = 0, os_call = 0, drain = 0;
};
struct Audit {
    AuditKind kind;
    AuditPhase phase = AuditPhase::boot;
    std::uint64_t frame = 0;
    std::uint16_t guest_tick = 0;
    std::uint64_t logical_vis = 0; // restore records only
    using Payload = std::variant<InputAudit, DeliveryAudit>;
    Payload payload;
    explicit Audit(AuditKind kind = AuditKind::input_before) noexcept :
        kind(kind), payload(kind == AuditKind::delivery
            ? Payload{std::in_place_type<DeliveryAudit>}
            : Payload{std::in_place_type<InputAudit>}) {}
    InputAudit& input() noexcept { return std::get<InputAudit>(payload); }
    const InputAudit& input() const noexcept { return std::get<InputAudit>(payload); }
    DeliveryAudit& delivery() noexcept { return std::get<DeliveryAudit>(payload); }
    const DeliveryAudit& delivery() const noexcept { return std::get<DeliveryAudit>(payload); }
};

// One execution-baton owner writes this clock. It never changes guest state.
struct AuditClock {
    std::uint64_t frame = 0;
    AuditPhase phase = AuditPhase::boot;
    bool started = false;
    bool prepare(std::uint16_t guest_tick) noexcept {
        const bool paired = !started || phase == AuditPhase::post_input;
        if (started) ++frame;
        started = true;
        phase = AuditPhase::pre_input;
        return paired && guest_tick == static_cast<std::uint16_t>(frame);
    }
    bool end(std::uint16_t guest_tick) noexcept {
        const bool valid = started && phase == AuditPhase::pre_input &&
            guest_tick == static_cast<std::uint16_t>(frame);
        phase = AuditPhase::post_input;
        return valid;
    }
};
bool audits_enabled() noexcept;
void record_audit(const Audit& audit) noexcept;
void audit_clock_error() noexcept;
void audit_overflow_error() noexcept;

// Checkpoint support. Boundary records go through the audit ring in producer order; they consume no audit seq, are not
// part of the audit hash and are counted in no footer total:
//   {"type":"restore","completed":n,"logical_vis":v}     a restore began (any log with audits)
//   {"type":"frontier","completed":n,"logical_vis":v}    a distinct paused frontier was reached (version 6 only)
//   {"type":"checkpoint","completed":n,"logical_vis":v}  a checkpoint was saved at that frontier (version 6 only)
// Each returns false and writes nothing unless audits are enabled (and, for frontier/checkpoint, the log is version 6),
// except that while the recorder has not started yet (it starts at the first input prepare) and expect_checkpoint_log()
// was called, the request is held and written first, in order, by start(). A full ring or a full holding list is the
// recorder's fail-closed error path (recording incomplete), never a silent loss.
// Version: a Metadata::checkpoint log is version 6 from its header; any other log that contains a restore record has
// its header version patched from 4 to 5 at close.
bool record_restore(std::uint64_t completed, std::uint64_t logical_vis) noexcept;
bool record_frontier(std::uint64_t completed, std::uint64_t logical_vis) noexcept;
bool record_checkpoint(std::uint64_t completed, std::uint64_t logical_vis) noexcept;
// Announces (before the recorder starts) that the log will be a Metadata::checkpoint log, so boundary records requested
// before its start are held instead of dropped. Cleared by start().
void expect_checkpoint_log() noexcept;
// True when no determinism log is active, or it was started with audits (the only channel that can carry the marker).
bool restore_marker_available() noexcept;
// Producer-side state of the recorder (class R at a checkpoint): the input pairing and the race/tick numbering of the
// tick records. The writer-side totals (seq, footer counts, audit hash) are append-only and never rewound.
struct Pairing {
    std::uint64_t next_input_frame = 0;
    bool awaiting_input_after = false, producer_in_race = false;
    std::uint64_t race_entries = 0; // races entered since the recorder started
    std::uint64_t race_tick = 0;    // next tick ordinal within the current race
};
Pairing pairing_get() noexcept;
void pairing_set(const Pairing& pairing) noexcept;
// The input boundary's audit clock (input_bridge.cpp).
AuditClock audit_clock_get() noexcept;
void audit_clock_set(const AuditClock& clock) noexcept;
} // namespace sk2::determinism
