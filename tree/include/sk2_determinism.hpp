#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "sk2_determinism_schema.h"
#include "sk2_determinism_events_schema.h"
#include "sk2_determinism_audits.hpp"

namespace sk2::determinism {

struct Metadata {
    std::string build_hash;
    std::string rom_hash;
    std::string mods_hash;
    std::string build_version;
    std::string architecture;
    std::string compiler;
    int rounding_mode = 0;
    bool events = false;
    bool audits = false;
    // SK2_CHECKPOINT=1 with audits: the log is version 6 from its first byte and carries frontier/checkpoint/restore
    // boundary records (sk2_determinism_audits.hpp). Ignored without audits.
    bool checkpoint = false;
};

struct FieldDescriptor {
    std::string_view group;
    std::string_view name;
};

#define SK2_DET_DESCRIPTOR(group, name, expression) FieldDescriptor{#group, #name},
inline constexpr std::array<FieldDescriptor, SK2_DET_RACE_WORDS> race_fields = {{
    SK2_DET_RACE_FIELDS(SK2_DET_DESCRIPTOR)
}};
inline constexpr std::array<FieldDescriptor, SK2_DET_PLAYER_WORDS> player_fields = {{
    SK2_DET_PLAYER_FIELDS(SK2_DET_DESCRIPTOR)
}};
inline constexpr std::array<FieldDescriptor, SK2_DET_PROJECTILE_WORDS> projectile_fields = {{
    SK2_DET_PROJECTILE_FIELDS(SK2_DET_DESCRIPTOR)
}};
#undef SK2_DET_DESCRIPTOR

struct Sample {
    std::uint32_t global_tick = 0;
    std::uint64_t absolute_frame = 0;
    std::uint32_t race_active = 0;
    std::uint32_t racer_count = 0;
    std::uint32_t projectile_count = 0;
    std::uint32_t error = 0;
    std::array<std::uint32_t, SK2_DET_MAX_WORDS> values{};
};

// Context only: event fields are never included in selected-state hashes.
// Signed guest values retain their raw uint32 bits.
struct Event {
    std::uint32_t kind = 0;
#define SK2_DET_EVENT_MEMBER(name) std::uint32_t name = 0;
    SK2_DET_EVENT_FIELDS(SK2_DET_EVENT_MEMBER)
#undef SK2_DET_EVENT_MEMBER
};

// Lifecycle calls belong to one control thread. stop() requires the serialized
// record()/record_event()/record_audit() producer to have stopped; start()
// must not race with any producer. Producers are externally serialized.
// Existing paths are never overwritten. A failed session can be restarted
// only after stop(). Neither producer allocates, performs I/O, locks, or waits.
bool start(const std::filesystem::path& path, const Metadata& metadata);
bool enabled() noexcept;
bool events_enabled() noexcept;
void record(const Sample& sample) noexcept;
void record_event(const Event& event) noexcept;
void stop() noexcept;

// Optional controller-tape provenance. Each argument must be one single-line
// JSON object with valid UTF-8 (the caller serializes it; it is not parsed
// further). Set provenance before start(): it is copied into the header as
// "input". Set the result after the input tape has stopped and before stop():
// it is written to the completion footer as "input". Empty clears. Control
// thread only. An invalid value is rejected (returns false) and clears.
bool set_input_provenance(std::string_view json);
bool set_input_result(std::string_view json);
// True only after stop() successfully closes a nonempty recording.
bool complete() noexcept;

} // namespace sk2::determinism
