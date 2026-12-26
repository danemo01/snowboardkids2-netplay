#pragma once
// The checkpoint domain of the tape position (class R): one implementation for the game ("sk2_tape", src/game/checkpoint.cpp)
// and for the fixtures ("ck_tape", tests/frame_step.cpp).
//
// The blob, and so the digest the checkpoint traces compare, is the CURSOR ALONE (tape entries consumed). It is the same in a
// straight replay and in the rollback session that wrote that replay's tape, so the two digest equal at every frontier, which is
// what compare-correction.py checks. The input mode and the entry count are not state: both are fixed for the whole process (a
// slot never outlives it) and they differ between a replay (the tape's length) and a session (0), so they must not be digested.

#include "sk2_input.hpp"
#include "ultramodern/checkpoint.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace sk2::tape_domain {

inline bool save(std::vector<std::uint8_t>& blob) {
    ultramodern::checkpoint::BlobWriter writer(blob);
    writer.put(input::replay_cursor());
    return true;
}

// Refused: a malformed blob, or a cursor beyond the replayed tape.
inline bool check(const std::vector<std::uint8_t>& blob, std::string& refusal) {
    ultramodern::checkpoint::BlobReader reader(blob);
    std::uint64_t cursor = 0;
    if (!reader.get(cursor) || !reader.done() || (input::mode() == input::Mode::replay && cursor > input::replay_count())) {
        refusal = "the input tape is not the checkpoint's tape";
        return false;
    }
    return true;
}

inline void restore(const std::vector<std::uint8_t>& blob) {
    ultramodern::checkpoint::BlobReader reader(blob);
    std::uint64_t cursor = 0;
    if (reader.get(cursor) && (input::mode() == input::Mode::replay || input::mode() == input::Mode::session)) input::replay_seek(cursor);
}

} // namespace sk2::tape_domain
