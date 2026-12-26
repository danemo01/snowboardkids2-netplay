#include "sk2_input_bridge.hpp"
#include "sk2_input.hpp"
#include "sk2_determinism_audit_bridge.hpp"
#include "sk2_scheduler_timeline.hpp"

#include <cstdint>

namespace {
// Pinned USA data_dump.toml; OSContPad is six guest bytes, not a native struct.
constexpr std::uint32_t pads_address = 0x800A1C08;
constexpr std::uint32_t present_address = 0x8008FE8E;
constexpr std::uint32_t connected_address = 0x800A9018;
constexpr std::uint32_t pending_address = 0x800A1C98;
constexpr std::uint32_t tick_address = 0x8009ADE0;
constexpr std::uint32_t index_address = 0x8008FE8C;
sk2::determinism::AuditClock audit_clock;
thread_local sk2::determinism::InputAudit applied_input;

// No guest calls/yields occur between the post-osRecv hook and the epilogue.
// Preserve the physical command queue independently of the recorded fresh bit.
thread_local bool restore_pending = false;
thread_local std::uint8_t physical_pending = 0;

gpr address(std::uint32_t value) {
    return static_cast<gpr>(static_cast<std::int64_t>(static_cast<std::int32_t>(value)));
}

bool zero_words(std::uint8_t* rdram, std::uint32_t at) {
    for (unsigned i = 0; i < 4; ++i) {
        if (MEM_W(i * 4, address(at)) != 0) return false;
    }
    return true;
}

void capture_derived(std::uint8_t* rdram, sk2::determinism::InputAudit& input) noexcept {
    for (unsigned i = 0; i < input.derived.size(); ++i) {
        auto& derived = input.derived[i];
        derived.x = MEM_B(i, address(0x800AB048));
        derived.y = MEM_B(i, address(0x800AB044));
        derived.held = MEM_W(i * 4, address(0x800AB050));
        derived.previous = MEM_W(i * 4, address(0x800AB1A0));
        derived.pressed = MEM_W(i * 4, address(0x800AFF10));
        derived.repeated = MEM_W(i * 4, address(0x800AB0A8));
        derived.repeat_count = MEM_BU(i, address(0x8008FE94));
    }
}

void capture_input_before(std::uint8_t* rdram, bool physical_fresh, bool logical_fresh) noexcept {
    if (!sk2::determinism::audits_enabled()) return;
    auto& input = applied_input;
    input.fresh = logical_fresh;
    input.present_mask = MEM_BU(0, address(present_address));
    input.connected_mask = MEM_BU(0, address(connected_address));
    for (unsigned i = 0; i < input.pads.size(); ++i) {
        const auto at = address(pads_address + i * 6);
        input.pads[i] = {MEM_HU(0, at), MEM_B(2, at), MEM_B(3, at), MEM_BU(4, at)};
    }
    input.physical_fresh = physical_fresh;
    input.physical_pending = MEM_BU(0, address(pending_address));
    input.physical_index = MEM_HU(0, address(index_address));
    capture_derived(rdram, input);
    sk2::determinism::Audit audit;
    audit.kind = sk2::determinism::AuditKind::input_before;
    sk2::determinism::stamp_audit(rdram, audit);
    audit.input() = input;
    sk2::determinism::record_audit(audit);
}
} // namespace

bool sk2::input::guest_boot_valid(std::uint8_t* rdram) noexcept {
    // initDisplayBuffers sets frame=1, completed=0. Before the first render,
    // gDisplayFramePending=0 prevents display messages advancing either value.
    if (MEM_HU(0, address(tick_address)) != 0 ||
        MEM_W(0, address(0x800AB064)) != 1 ||
        MEM_W(0, address(0x800AB12C)) != 0) return false;
    for (unsigned i = 0; i < 4; ++i) {
        if (MEM_BU(i, address(0x800AB048)) != 0 || // processed stick X
            MEM_BU(i, address(0x800AB044)) != 0 || // processed stick Y
            MEM_BU(i, address(0x8008FE94)) != 0) return false; // repeat count
    }
    return zero_words(rdram, 0x800AB050) && // held
           zero_words(rdram, 0x800AB1A0) && // previous held
           zero_words(rdram, 0x800AFF10) && // pressed edges
           zero_words(rdram, 0x800AB0A8);   // repeated inputs
}

void sk2::determinism::prepare_input_audit(std::uint8_t* rdram) noexcept {
    if (!audits_enabled()) return;
    if (!audit_clock.prepare(MEM_HU(0, address(tick_address)))) audit_clock_error();
}

void sk2::determinism::stamp_audit(std::uint8_t* rdram, Audit& audit) noexcept {
    audit.frame = audit_clock.frame;
    audit.phase = audit_clock.phase;
    audit.guest_tick = MEM_HU(0, address(tick_address));
}

std::uint64_t sk2::determinism::audit_frame() noexcept { return audit_clock.frame; }

sk2::determinism::AuditClock sk2::determinism::audit_clock_get() noexcept { return audit_clock; }
void sk2::determinism::audit_clock_set(const AuditClock& clock) noexcept { audit_clock = clock; }

// True between sk2_input_begin and sk2_input_end (written only by the main guest; read at a paused frontier).
static bool input_transaction = false;
bool sk2::input::transaction_open() noexcept { return input_transaction; }

extern "C" int sk2_input_begin(std::uint8_t* rdram, recomp_context* ctx) {
    input_transaction = true;
    const bool tape_active = sk2::input::active();
    if (!tape_active && !sk2::determinism::audits_enabled()) return 1;

    const bool actual_fresh = ctx->r2 == 0;
    if (!tape_active) {
        capture_input_before(rdram, actual_fresh, actual_fresh);
        return 1;
    }
    const auto pending = actual_fresh ? 0 : MEM_BU(0, address(pending_address));
    const bool replay = sk2::input::serving(); // replay or rollback session: the exchange overwrites what the guest read
    sk2::input::Frame frame;
    if (!replay) {
        frame.fresh = actual_fresh;
        frame.present_mask = MEM_BU(0, address(present_address));
        frame.connected_mask = MEM_BU(0, address(connected_address));
        for (unsigned i = 0; i < frame.pads.size(); ++i) {
            const auto at = address(pads_address + i * 6);
            auto& pad = frame.pads[i];
            pad.buttons = MEM_HU(0, at);
            pad.x = MEM_B(2, at);
            pad.y = MEM_B(3, at);
            pad.error = MEM_BU(4, at);
        }
    }
    const auto tick = MEM_HU(0, address(tick_address));
    if (sk2::input::exchange(tick, frame) != sk2::input::Status::ready) {
        input_transaction = false; // the guest stops here: no end hook follows
        return 0;
    }
    if (!replay) {
        capture_input_before(rdram, actual_fresh, frame.fresh);
        return 1; // Recording never changes ctx or guest memory.
    }

    physical_pending = static_cast<std::uint8_t>(pending);
    restore_pending = true;
    ctx->r2 = frame.fresh ? 0 : static_cast<gpr>(-1);
    MEM_B(0, address(present_address)) = frame.present_mask;
    MEM_B(0, address(connected_address)) = frame.connected_mask;
    for (unsigned i = 0; i < frame.pads.size(); ++i) {
        const auto at = address(pads_address + i * 6);
        const auto& pad = frame.pads[i];
        MEM_H(0, at) = pad.buttons;
        MEM_B(2, at) = pad.x;
        MEM_B(3, at) = pad.y;
        MEM_B(4, at) = pad.error;
    }
    capture_input_before(rdram, actual_fresh, frame.fresh);
    return 1;
}

extern "C" void sk2_input_end(std::uint8_t* rdram, recomp_context*) {
    input_transaction = false;
    sk2::determinism::scheduler_input_end();
    if (restore_pending) {
        MEM_B(0, address(pending_address)) = physical_pending;
        restore_pending = false;
    }
    if (!sk2::determinism::audits_enabled()) return;
    if (!audit_clock.end(MEM_HU(0, address(tick_address)))) {
        sk2::determinism::audit_clock_error();
        return;
    }
    capture_derived(rdram, applied_input);
    applied_input.physical_pending = MEM_BU(0, address(pending_address));
    applied_input.physical_index = MEM_HU(0, address(index_address));
    sk2::determinism::Audit audit;
    audit.kind = sk2::determinism::AuditKind::input_after;
    sk2::determinism::stamp_audit(rdram, audit);
    audit.input() = applied_input;
    sk2::determinism::record_audit(audit);
}
