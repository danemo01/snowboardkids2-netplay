#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Bounded raw controller-boundary tape. Recording and replay never use host
// time or render frames: a tape is an exact sequence of main-thread ticks.
// Replay never falls back to neutral or physical input; end of tape and every
// error are reported to the caller, which must stop before deriving a tick.
// A tape does not restore initial state: its header records the start
// assumptions (tick, save fingerprint, ROM and mod identity) which replay
// verifies. Integrity is an FNV-1a-64 diagnostic hash, not authenticity.
namespace sk2::input {

struct Pad {
    std::uint16_t buttons = 0;
    std::int8_t x = 0;
    std::int8_t y = 0;
    std::uint8_t error = 0;
};

struct Frame {
    bool fresh = false;
    std::uint8_t present_mask = 0;
    std::uint8_t connected_mask = 0;
    std::array<Pad, 4> pads{};
};

// Identity strings must be printable ASCII, at most 255 bytes each.
struct Identity {
    std::string rom_hash;
    std::string mods_hash;
    std::string build_hash;     // executable fingerprint; covered by allow_build_difference
    std::string build_version;
    std::string initial_save_hash;
    std::uint32_t initial_save_size = 0;
};

enum class Mode : unsigned char { off, record, replay, session };
enum class Status : unsigned char { ready, finished, error };

// Lifecycle calls (start_*, stop, result, *_json) and exchange/tick_status are
// externally serialized, not tied to one thread: start before the first
// exchange, stop only after the game thread has finished exchanging (a join
// or equivalent happens-before edge). Failure details are available from
// error(). A tape, including header and footer, is limited to 64 MiB for both
// recording (exceeding it is a sticky error) and replay.
// Record creates the file exclusively. Replay validates the whole tape and its
// compatibility with `identity` before returning true. Enforced: format,
// start_tick, rom_hash, mods_hash, initial_save_hash, initial_save_size, and
// build_hash/build_version unless allow_build_difference.
bool start_record(const std::filesystem::path& path, const Identity& identity,
                  std::uint16_t start_tick);
bool start_replay(const std::filesystem::path& path, const Identity& identity,
                  bool allow_build_difference, std::uint16_t start_tick);

bool active() noexcept;
bool replaying() noexcept;
Mode mode() noexcept;
// True in replay and session mode: the guest is handed frames from the input layer (the exchange overwrites what it
// sampled), as opposed to record mode where the guest's own sample is captured.
bool serving() noexcept;

// Non-consuming. Off/record: ready unless a sticky error exists. Replay: ready
// iff an unconsumed entry is expected at `tick` (start_tick + index, modulo
// 65536); finished once every entry is consumed; error on a sticky error or
// tick mismatch (which becomes sticky).
Status tick_status(std::uint16_t tick) noexcept;

// Checkpoint support, replay only. replay_cursor is the number of consumed entries; replay_seek moves that cursor to a
// value previously observed (<= replay_count) and fails (false, nothing changed) in any other mode or after a failure.
std::uint64_t replay_cursor() noexcept;
std::uint64_t replay_count() noexcept;
bool replay_seek(std::uint64_t index) noexcept;

// Rollback session (Mode::session). The caller owns a FrameServer: the exchange asks it for the frame of record `index`
// (the cursor, the same index replay uses) and never decodes a tape. Serving is replay-like: `serving()` is true,
// checkpoint restores may move the cursor back with replay_seek (backward only; replay_count() is 0 in this mode). The
// session's CONFIRMED input is committed in order with session_commit and written as an ordinary record-mode tape (same
// header, 23-byte records, footer written by stop()), so a straight SK2_INPUT_REPLAY of it is the reference run.
class FrameServer {
public:
    enum class Result : unsigned char { ready, finished, missing };
    virtual ~FrameServer() = default;
    // Pure lookup (no side effect): the frame to serve as record `index`, `finished` when the source has no such record
    // and never will (end of a scripted source), `missing` when it should exist but does not (a session bug: sticky error).
    virtual Result serve(std::uint64_t index, Frame& out) noexcept = 0;
};
// The server must outlive the session (stop()). Creates `committed_tape` exclusively, like start_record.
bool start_session(const std::filesystem::path& committed_tape, const Identity& identity, std::uint16_t start_tick,
                   FrameServer* server);
// Next confirmed record, strictly in order. False after a sticky error (the session must halt). Never blocks or allocates.
bool session_commit(const Frame& confirmed) noexcept;
std::uint64_t session_committed() noexcept; // records committed so far
// Reads and validates a tape exactly as start_replay does (format, footer, hash, start tick, ROM/mod/save identity, build
// unless allowed) but starts nothing: the records are returned for a scripted source. On failure `error` says why.
bool load_tape(const std::filesystem::path& path, const Identity& identity, bool allow_build_difference,
               std::uint16_t start_tick, std::vector<Frame>& frames, std::string& error);

// Speculative input override (Gate H corrected resimulation), replay only. For tape records [first, first + count) the
// listed pads' buttons/stick (x, y) handed to the guest are replaced after the record is decoded; fresh, masks and the
// per-pad errno stay the tape's. The tape, its hash, cursor, consumed count and EOF semantics are unchanged (an overridden
// frame still consumes its record). Overrides are not part of any checkpoint and are not cleared by a restore: the caller
// clears them. Control-thread calls, valid only while no guest runs (a paused frontier).
struct OverridePad {
    bool set = false; // false: keep the tape's pad
    std::uint16_t buttons = 0;
    std::int8_t x = 0;
    std::int8_t y = 0;
};
struct Override {
    std::uint64_t first = 0, count = 0;
    std::array<OverridePad, 4> pads{};
};
enum class OverrideResult : unsigned char {
    ok, not_replay, invalid, past /* first < cursor */, beyond_tape, overlap, full
};
OverrideResult override_set(const Override& request) noexcept;
void override_clear() noexcept;
std::vector<Override> override_list();
// Frames served from an override since the replay started (diagnostic; not rewound by a restore).
std::uint64_t override_applied() noexcept;
// True with the smallest `first` of any active range that starts before the cursor, i.e. one that has already been applied
// (at least in part). A checkpoint is refused while this holds.
bool override_consumed(std::uint64_t& first) noexcept;
// The checkpoint refusal text for that situation (empty when a checkpoint may proceed); what the checkpoint glue returns.
std::string override_checkpoint_refusal();

// Consuming. Record queues the frame without allocation, I/O or blocking and
// requires `tick` to continue the exact sequence. Replay overwrites `frame`
// with the next entry. finished/error leave `frame` untouched and consume
// nothing. Calling while !active() is an error.
Status exchange(std::uint16_t tick, Frame& frame) noexcept;

// First sticky failure (start or runtime); empty if none. Valid until the
// next start_*.
std::string_view error() noexcept;

// Idempotent. Record: drain, write footer, close. Replay: close.
void stop() noexcept;

struct Result {
    Mode mode = Mode::off;
    // Record: footer written and closed successfully. Replay: the whole tape
    // was consumed exactly with no error.
    bool ok = false;
    std::uint64_t tape_id = 0;
    std::uint64_t ticks = 0;         // recorded, or consumed by replay
    std::uint64_t frames = 0;        // total tape records
    std::uint64_t content_hash = 0;  // FNV-1a-64 of tape header and records
    std::string error;
};
// Meaningful after stop().
Result result();

// One JSON object each. provenance_json() is available after a successful
// start_*; result_json() after stop().
std::string provenance_json();
std::string result_json();

} // namespace sk2::input
