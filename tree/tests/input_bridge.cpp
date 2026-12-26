#include "sk2_input.hpp"
#include "sk2_determinism_audits.hpp"
#include "sk2_determinism.hpp"
#include "sk2_determinism_audit_bridge.hpp"
#include "json/json.hpp"
#include "sk2_input_bridge.hpp"

#include <array>
#include <fstream>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace input = sk2::input;
namespace {
constexpr std::uint32_t pads = 0x800A1C08;
constexpr std::uint32_t present = 0x8008FE8E;
constexpr std::uint32_t connected = 0x800A9018;
constexpr std::uint32_t pending = 0x800A1C98;
constexpr std::uint32_t tick = 0x8009ADE0;
constexpr std::uint32_t ring = 0x8008FE8C;

gpr address(std::uint32_t at) {
    return static_cast<gpr>(static_cast<std::int64_t>(static_cast<std::int32_t>(at)));
}
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void set_frame(std::uint8_t* rdram, const input::Frame& frame) {
    MEM_B(0, address(present)) = frame.present_mask;
    MEM_B(0, address(connected)) = frame.connected_mask;
    for (unsigned i = 0; i < 4; ++i) {
        const auto at = address(pads + i * 6);
        MEM_H(0, at) = frame.pads[i].buttons;
        MEM_B(2, at) = frame.pads[i].x;
        MEM_B(3, at) = frame.pads[i].y;
        MEM_B(4, at) = frame.pads[i].error;
    }
}
void require_frame(std::uint8_t* rdram, const input::Frame& frame) {
    require(MEM_BU(0, address(present)) == frame.present_mask, "present mask differs");
    require(MEM_BU(0, address(connected)) == frame.connected_mask, "connected mask differs");
    for (unsigned i = 0; i < 4; ++i) {
        const auto at = address(pads + i * 6);
        require(MEM_HU(0, at) == frame.pads[i].buttons, "raw buttons differ");
        require(MEM_B(2, at) == frame.pads[i].x, "signed stick X differs");
        require(MEM_B(3, at) == frame.pads[i].y, "signed stick Y differs");
        require(MEM_BU(4, at) == frame.pads[i].error, "raw errno differs");
        require(MEM_BU(5, at) == 0xA0 + i, "OSContPad padding overwritten");
    }
}
void boot_checks(std::uint8_t* rdram) {
    MEM_W(0, address(0x800AB064)) = 1;
    require(input::guest_boot_valid(rdram), "initialized boot rejected");
    constexpr std::array bytes = {0x800AB048u, 0x800AB044u, 0x8008FE94u};
    for (const auto at : bytes) {
        for (unsigned i = 0; i < 4; ++i) {
            MEM_B(i, address(at)) = 1;
            require(!input::guest_boot_valid(rdram), "nonzero initial input byte accepted");
            MEM_B(i, address(at)) = 0;
        }
    }
    constexpr std::array words = {0x800AB050u, 0x800AB1A0u, 0x800AFF10u, 0x800AB0A8u};
    for (const auto at : words) {
        for (unsigned i = 0; i < 4; ++i) {
            MEM_W(i * 4, address(at)) = 0x8000;
            require(!input::guest_boot_valid(rdram), "nonzero initial input word accepted");
            MEM_W(i * 4, address(at)) = 0;
        }
    }
    MEM_H(0, address(tick)) = 1;
    require(!input::guest_boot_valid(rdram), "mid-session tick accepted as boot");
    MEM_H(0, address(tick)) = 0;
    MEM_W(0, address(0x800AB064)) = 2;
    require(!input::guest_boot_valid(rdram), "advanced frame counter accepted as boot");
    MEM_W(0, address(0x800AB064)) = 1;
    MEM_W(0, address(0x800AB12C)) = 1;
    require(!input::guest_boot_valid(rdram), "completed frame accepted as boot");
    MEM_W(0, address(0x800AB12C)) = 0;
    MEM_B(0, address(present)) = 0xA;
    MEM_B(0, address(connected)) = 0;
    MEM_B(0, address(pending)) = 1;
    MEM_H(0, address(ring)) = 9;
    require(input::guest_boot_valid(rdram), "physical hardware state enforced as portable identity");
}
} // namespace

int main() {
    const auto path = std::filesystem::temp_directory_path() /
        ("sk2-input-bridge-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin");
    try {
        std::vector<std::uint8_t> memory(16 * 1024 * 1024);
        auto* rdram = memory.data();
        boot_checks(rdram);
        for (unsigned i = 0; i < 4; ++i) MEM_B(5, address(pads + i * 6)) = 0xA0 + i;
        recomp_context ctx{};
        ctx.r2 = static_cast<gpr>(-1);
        ctx.r31 = 0x12345678;
        require(sk2_input_begin(rdram, &ctx) == 1, "disabled bridge rejected live input");
        require(ctx.r2 == static_cast<gpr>(-1), "disabled bridge changed physical result");
        require(MEM_BU(0, address(pending)) == 1, "disabled bridge changed pending");

        input::Identity identity;
        identity.rom_hash = "rom";
        identity.mods_hash = "mods";
        identity.build_hash = "build";
        identity.build_version = "2.0.2+test";
        identity.initial_save_hash = "zero-save";
        identity.initial_save_size = 512;
        std::array<input::Frame, 4> frames{};
        for (unsigned f = 0; f < frames.size(); ++f) {
            auto& frame = frames[f];
            frame.fresh = (f & 1) == 0;
            frame.present_mask = f == 0 ? 0xF : 0xB;
            frame.connected_mask = f == 0 ? 0xF : 0x3;
            for (unsigned i = 0; i < 4; ++i) {
                auto& pad = frame.pads[i];
                pad.buttons = f < 2 ? static_cast<std::uint16_t>(0x8000u >> i) : 0;
                pad.x = i & 1 ? 127 : -128;
                pad.y = static_cast<std::int8_t>(static_cast<int>(i) * 40 - 60);
                pad.error = i == 2 ? 8 : 0;
            }
        }
        require(input::start_record(path, identity, 0), "cannot start bridge recording");
        for (unsigned f = 0; f < frames.size(); ++f) {
            set_frame(rdram, frames[f]);
            MEM_H(0, address(tick)) = f;
            MEM_B(0, address(pending)) = 1;
            ctx.r2 = frames[f].fresh ? 0 : static_cast<gpr>(-1);
            const auto original = ctx;
            require(sk2_input_begin(rdram, &ctx) == 1, "record exchange failed");
            require(std::memcmp(&ctx, &original, sizeof(ctx)) == 0, "recording changed guest registers");
            require_frame(rdram, frames[f]);
            sk2_input_end(rdram, &ctx);
            require(MEM_BU(0, address(pending)) == 1, "recording changed physical pending");
        }
        input::stop();
        require(input::result().ok, "bridge recording did not finalize");

        require(input::start_replay(path, identity, false, 0), "cannot start bridge replay");
        for (unsigned f = 0; f < frames.size(); ++f) {
            input::Frame physical;
            physical.present_mask = 1;
            physical.connected_mask = 1;
            physical.pads[0] = {0xFFFF, 17, -17, 4};
            set_frame(rdram, physical);
            MEM_H(0, address(tick)) = f;
            MEM_B(0, address(pending)) = 1;
            MEM_H(0, address(ring)) = 9;
            const bool actual_fresh = !frames[f].fresh;
            ctx.r2 = actual_fresh ? 0 : static_cast<gpr>(-1);
            auto expected = ctx;
            expected.r2 = frames[f].fresh ? 0 : static_cast<gpr>(-1);
            require(input::tick_status(f) == input::Status::ready, "replay guard consumed a frame");
            require(sk2_input_begin(rdram, &ctx) == 1, "replay exchange failed");
            require(std::memcmp(&ctx, &expected, sizeof(ctx)) == 0, "replay changed unrelated registers");
            require_frame(rdram, frames[f]);
            // Original processing only clears pending on its fresh branch.
            if (frames[f].fresh) MEM_B(0, address(pending)) = 0;
            sk2_input_end(rdram, &ctx);
            require(MEM_BU(0, address(pending)) == (actual_fresh ? 0 : 1), "physical pending followed replay instead of real queue result");
            require(MEM_HU(0, address(ring)) == 9, "bridge changed shared command ring index");
        }
        MEM_H(0, address(tick)) = frames.size();
        require(input::tick_status(frames.size()) == input::Status::finished, "EOF guard did not stop before next input tick");
        const auto at_eof = ctx;
        require(sk2_input_begin(rdram, &ctx) == 0, "EOF fell back to physical input");
        require(std::memcmp(&ctx, &at_eof, sizeof(ctx)) == 0, "EOF altered guest registers");
        require_frame(rdram, frames.back());
        input::stop();
        require(input::result().ok, "complete bridge replay marked incomplete");

        // Checkpoint support: the replay cursor moves back and forward over an in-memory tape, and the bridge reports an
        // open input transaction between sk2_input_begin and sk2_input_end.
        require(!input::replay_seek(0), "a replay cursor was moved with no replay active");
        require(input::start_replay(path, identity, false, 0), "cannot restart replay for the cursor test");
        require(input::replay_count() == frames.size() && input::replay_cursor() == 0, "a new replay does not start at 0");
        require(!sk2::input::transaction_open(), "a transaction was open outside the bridge");
        MEM_H(0, address(tick)) = 0;
        MEM_B(0, address(pending)) = 1;
        require(sk2_input_begin(rdram, &ctx) == 1, "cursor replay exchange failed");
        require(sk2::input::transaction_open(), "begin did not open the input transaction");
        require_frame(rdram, frames[0]);
        sk2_input_end(rdram, &ctx);
        require(!sk2::input::transaction_open() && input::replay_cursor() == 1, "end did not close the transaction");
        require(input::replay_seek(0) && input::replay_cursor() == 0, "the cursor could not rewind");
        MEM_H(0, address(tick)) = 0;
        require(sk2_input_begin(rdram, &ctx) == 1, "rewound replay did not serve the first frame again");
        require_frame(rdram, frames[0]);
        sk2_input_end(rdram, &ctx);
        require(!input::replay_seek(frames.size() + 1) && input::replay_cursor() == 1, "a cursor past the tape was accepted");
        require(input::replay_seek(frames.size()) && input::tick_status(frames.size()) == input::Status::finished,
            "the cursor could not move to the end of the tape");
        input::stop();
        require(!input::replay_seek(0), "a stopped replay accepted a cursor move");

        // Speculative override (Gate H). Refused outside a replay; applied exactly on its frames; the tape accounting
        // (consumption, cursor, hash, EOF) is unchanged; the determinism input audit shows the APPLIED values; a seek back
        // plus an explicit clear reproduces the tape by value, and nothing here ever exchanges backwards.
        {
            input::Override request;
            request.first = 1;
            request.count = 2;
            request.pads[1] = {true, 0x1234, 7, -9};
            require(input::override_set(request) == input::OverrideResult::not_replay, "an override was accepted with no replay");
            const auto audit_path = std::filesystem::temp_directory_path() /
                ("sk2-input-override-audit-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".ndjson");
            sk2::determinism::Metadata metadata;
            metadata.audits = true;
            require(sk2::determinism::start(audit_path, metadata), "the override audit log did not start");
            require(input::start_replay(path, identity, false, 0), "cannot start the override replay");
            const auto step_frame = [&](unsigned f) {
                input::Frame seen;
                MEM_H(0, address(tick)) = f;
                sk2::determinism::prepare_input_audit(rdram);
                ctx.r2 = 0;
                require(sk2_input_begin(rdram, &ctx) == 1, "override replay exchange failed");
                seen.present_mask = MEM_BU(0, address(present));
                seen.connected_mask = MEM_BU(0, address(connected));
                for (unsigned i = 0; i < 4; ++i) {
                    const auto at = address(pads + i * 6);
                    seen.pads[i] = {MEM_HU(0, at), MEM_B(2, at), MEM_B(3, at), MEM_BU(4, at)};
                }
                sk2_input_end(rdram, &ctx);
                return seen;
            };
            const auto same = [](const input::Frame& a, const input::Frame& b) {
                if (a.present_mask != b.present_mask || a.connected_mask != b.connected_mask) return false;
                for (unsigned i = 0; i < 4; ++i)
                    if (a.pads[i].buttons != b.pads[i].buttons || a.pads[i].x != b.pads[i].x || a.pads[i].y != b.pads[i].y ||
                        a.pads[i].error != b.pads[i].error) return false;
                return true;
            };
            require(same(step_frame(0), frames[0]), "frame 0 differs from the tape");
            // What a restore does for the tape and the audit clock (the sk2_tape and sk2_audit domains).
            const auto clock_at_1 = sk2::determinism::audit_clock_get();
            const auto pairing_at_1 = sk2::determinism::pairing_get();
            const auto seek_back = [&] {
                require(input::replay_seek(1), "the cursor could not seek back");
                sk2::determinism::audit_clock_set(clock_at_1);
                sk2::determinism::pairing_set(pairing_at_1);
            };
            // Refusals: past, empty, no pad, beyond the tape, overlap, too many.
            auto bad = request;
            bad.first = 0;
            require(input::override_set(bad) == input::OverrideResult::past, "an override of applied history was accepted");
            bad = request;
            bad.count = 0;
            require(input::override_set(bad) == input::OverrideResult::invalid, "an empty range was accepted");
            bad = request;
            bad.pads = {};
            require(input::override_set(bad) == input::OverrideResult::invalid, "a range with no pad was accepted");
            bad = request;
            bad.first = 3;
            bad.count = 2;
            require(input::override_set(bad) == input::OverrideResult::beyond_tape, "a range past the tape end was accepted");
            require(input::override_list().empty() && input::override_applied() == 0, "a refused override changed the table");
            require(input::override_set(request) == input::OverrideResult::ok, "a valid override was refused");
            bad = request;
            bad.first = 2;
            bad.count = 1;
            require(input::override_set(bad) == input::OverrideResult::overlap, "an overlapping override was accepted");
            require(input::override_list().size() == 1 && input::override_list()[0].first == 1, "the override table is wrong");
            // Frames 1 and 2 carry pad 1's override only; every other field is the tape's. Frame 3 is untouched.
            auto expected = frames[1];
            expected.pads[1].buttons = 0x1234;
            expected.pads[1].x = 7;
            expected.pads[1].y = -9;
            require(same(step_frame(1), expected), "override frame 1 was not applied exactly (or touched more than its pads)");
            expected = frames[2];
            expected.pads[1].buttons = 0x1234;
            expected.pads[1].x = 7;
            expected.pads[1].y = -9;
            require(same(step_frame(2), expected), "override frame 2 was not applied exactly");
            require(same(step_frame(3), frames[3]), "a frame after the range was changed");
            require(input::override_applied() == 2 && input::replay_cursor() == frames.size() &&
                    input::tick_status(frames.size()) == input::Status::finished,
                "an overridden frame did not consume its tape record, or EOF semantics changed");
            // An applied range blocks a checkpoint; clearing it lifts that.
            std::uint64_t first = 99;
            require(input::override_consumed(first) && first == 1 && !input::override_checkpoint_refusal().empty(),
                "an applied override did not block a checkpoint");
            // Correction: seek (the checkpoint domain's only way back), clear, replay: the tape's values by value.
            seek_back();
            input::override_clear();
            require(input::override_list().empty() && input::override_checkpoint_refusal().empty() && input::override_applied() == 2,
                "clear did not empty the table (or changed the applied count)");
            for (unsigned f = 1; f < frames.size(); ++f) require(same(step_frame(f), frames[f]), "the corrected frame differs from the tape");
            // A future range does not block a checkpoint; overriding with the tape's own values is a no-op by value.
            seek_back();
            input::Override own;
            own.first = 2;
            own.count = 1;
            for (unsigned i = 0; i < 4; ++i) own.pads[i] = {true, frames[2].pads[i].buttons, frames[2].pads[i].x, frames[2].pads[i].y};
            require(input::override_set(own) == input::OverrideResult::ok && input::override_checkpoint_refusal().empty(),
                "a future override blocked a checkpoint");
            for (unsigned f = 1; f < frames.size(); ++f) require(same(step_frame(f), frames[f]), "the tape's own values changed a frame");
            input::override_clear();
            input::stop();
            require(input::result().ok && input::result().frames == frames.size(), "the replay result changed under overrides");
            require(input::override_list().empty(), "stop did not clear the overrides");
            sk2::determinism::stop();
            // The audit shows the applied values: input_before of frame 1 carries pad 1's override.
            std::ifstream log(audit_path);
            std::string text;
            unsigned seen = 0;
            while (std::getline(log, text)) {
                const auto record = nlohmann::json::parse(text);
                if (record.at("type") != "input_before" || record.at("frame") != 1) continue;
                const auto pad = record.at("pads")[1];
                if (seen++ == 0) // the first pass is the overridden one
                    require(pad[0] == 0x1234 && pad[1] == 7 && pad[2] == -9, "the input audit does not show the applied override");
                else if (seen == 2) // the corrected pass shows the tape's own values again
                    require(pad[0] == frames[1].pads[1].buttons, "the corrected pass's audit still shows the override");
            }
            require(seen >= 2, "the audit lacks the overridden and the corrected pass of frame 1");
            std::filesystem::remove(audit_path);
        }

        // The audit clock and recorder pairing are plain restorable state.
        const auto clock = sk2::determinism::audit_clock_get();
        sk2::determinism::AuditClock moved;
        moved.frame = 41;
        moved.phase = sk2::determinism::AuditPhase::post_input;
        moved.started = true;
        sk2::determinism::audit_clock_set(moved);
        const auto round_trip = sk2::determinism::audit_clock_get();
        require(round_trip.frame == 41 && round_trip.phase == moved.phase && round_trip.started,
            "the audit clock did not round-trip");
        sk2::determinism::audit_clock_set(clock);
        const auto pairing = sk2::determinism::pairing_get();
        sk2::determinism::pairing_set({9, false, false});
        require(sk2::determinism::pairing_get().next_input_frame == 9, "the recorder pairing did not round-trip");
        sk2::determinism::pairing_set(pairing);

        // Rollback session (Mode::session): the exchange serves what a FrameServer holds (the corrected history) instead of a
        // decoded tape, the cursor moves back only, the CONFIRMED input is committed in order and written as an ordinary tape.
        {
            struct Server final : input::FrameServer {
                std::vector<input::Frame> history;
                std::uint64_t total = 4;
                Result serve(std::uint64_t index, input::Frame& out) noexcept override {
                    if (index < history.size()) { out = history[index]; return Result::ready; }
                    return index >= total ? Result::finished : Result::missing;
                }
            } server;
            const auto same = [](const input::Frame& a, const input::Frame& b) {
                if (a.fresh != b.fresh || a.present_mask != b.present_mask || a.connected_mask != b.connected_mask) return false;
                for (unsigned i = 0; i < 4; ++i)
                    if (a.pads[i].buttons != b.pads[i].buttons || a.pads[i].x != b.pads[i].x || a.pads[i].y != b.pads[i].y ||
                        a.pads[i].error != b.pads[i].error) return false;
                return true;
            };
            const auto raw = [](const std::filesystem::path& file) {
                std::ifstream in(file, std::ios::binary);
                return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            };
            const auto committed = path.string() + ".committed";
            std::error_code ignored;
            std::filesystem::remove(committed, ignored);

            // load_tape: the records as start_replay would decode them, and the same refusals.
            std::vector<input::Frame> loaded;
            std::string error;
            require(input::load_tape(path, identity, false, 0, loaded, error) && loaded.size() == frames.size(), "load_tape refused a good tape");
            for (unsigned f = 0; f < frames.size(); ++f) require(same(loaded[f], frames[f]), "load_tape decoded a record differently");
            auto other = identity;
            other.rom_hash = "another-rom";
            require(!input::load_tape(path, other, false, 0, loaded, error) && error == "input tape ROM identity differs from the live run" && loaded.empty(),
                "load_tape accepted a tape of another ROM (or kept records)");
            require(!input::load_tape(path, identity, false, 5, loaded, error) && error == "input tape start tick differs from the live start tick",
                "load_tape accepted another start tick");
            other = identity;
            other.build_hash = "another-build";
            require(!input::load_tape(path, other, false, 0, loaded, error) && input::load_tape(path, other, true, 0, loaded, error),
                "load_tape's build identity rule differs from start_replay's");
            require(!input::load_tape(path.string() + ".missing", identity, false, 0, loaded, error) && !error.empty(), "load_tape accepted a missing file");
            require(!input::session_commit(frames[0]) && !input::replay_seek(0) && !input::serving(), "session calls worked with no session");

            // A session needs a server; the tape it writes is created exclusively, like a recording.
            require(!input::start_session(committed, identity, 0, nullptr), "a session without a frame server was started");
            require(input::start_session(committed, identity, 0, &server), "cannot start the session");
            require(input::mode() == input::Mode::session && input::serving() && !input::replaying() && input::active(),
                "a session is not reported as serving");
            require(input::provenance_json().rfind("{\"mode\":\"record\"", 0) == 0,
                "a session's determinism log input mode is not record (the log vocabulary is record or replay)");
            require(input::replay_count() == 0 && input::replay_cursor() == 0, "a new session does not start at cursor 0");
            require(!input::start_replay(path, identity, false, 0) && !input::start_record(committed + "2", identity, 0),
                "a second input session was started over a running one");
            require(input::mode() == input::Mode::session, "a refused start disturbed the session");

            // Served frames come from the server, not from the guest's own sample, whatever the physical device says.
            server.history = {frames[0], frames[1], frames[2]};
            const auto serve = [&](unsigned f) {
                input::Frame physical;
                physical.present_mask = 1;
                physical.connected_mask = 1;
                physical.pads[0] = {0xFFFF, 17, -17, 4};
                set_frame(rdram, physical);
                MEM_H(0, address(tick)) = f;
                MEM_B(0, address(pending)) = 1;
                ctx.r2 = 0;
                require(sk2_input_begin(rdram, &ctx) == 1, "a session exchange failed");
                sk2_input_end(rdram, &ctx);
            };
            for (unsigned f = 0; f < 3; ++f) { serve(f); require_frame(rdram, frames[f]); }
            require(input::replay_cursor() == 3, "the session cursor did not follow the exchanges");
            require(input::tick_status(3) == input::Status::ready, "the cursor past the history is not ready (the exchange is the strict one)");
            // A rollback: the cursor goes back (only back), the history holds the correction, the guest is served it.
            require(!input::replay_seek(4) && input::replay_cursor() == 3, "the cursor moved forward");
            require(input::replay_seek(1) && input::replay_cursor() == 1, "the cursor could not move back");
            server.history[1] = frames[3];
            serve(1);
            require_frame(rdram, frames[3]);
            server.history[2] = frames[0];
            serve(2);
            require_frame(rdram, frames[0]);
            server.history.push_back(frames[3]);
            serve(3);
            require_frame(rdram, frames[3]);
            // The end of a bounded source is the session's to announce, never the input layer's: no `finished` guard.
            MEM_H(0, address(tick)) = 4;
            require(input::tick_status(4) == input::Status::ready, "a session reported finished by itself");
            // Confirmed input is committed in order; a record that is not canonical is refused and is sticky.
            for (unsigned f = 0; f < frames.size(); ++f) require(input::session_commit(frames[f]) && input::session_committed() == f + 1, "a commit was refused");
            input::stop();
            require(input::result().ok && input::result().ticks == frames.size() && input::result().frames == frames.size(),
                "the committed tape did not finalize");
            require(!input::session_commit(frames[0]) && !input::serving(), "a stopped session accepted a commit");
            require(input::result_json().rfind("{\"mode\":\"record\"", 0) == 0,
                "a finished session's determinism log footer input mode is not record");
            // The committed tape is an ordinary tape holding exactly the confirmed records, byte for byte.
            std::vector<input::Frame> written;
            require(input::load_tape(committed, identity, false, 0, written, error) && written.size() == frames.size(), "the committed tape is not a valid tape");
            for (unsigned f = 0; f < frames.size(); ++f) require(same(written[f], frames[f]), "a committed record differs from the confirmed input");
            const auto a = raw(path), b = raw(std::filesystem::path(committed));
            constexpr std::size_t body = frames.size() * 23 + 24;
            require(a.size() == b.size() && std::equal(a.end() - body, a.end() - 24, b.end() - body),
                "the committed records are not byte-equal to the recorded ones");
            require(input::start_replay(committed, identity, false, 0), "the committed tape does not replay");
            for (unsigned f = 0; f < frames.size(); ++f) { MEM_H(0, address(tick)) = f; require(sk2_input_begin(rdram, &ctx) == 1, "replay of the committed tape failed"); require_frame(rdram, frames[f]); sk2_input_end(rdram, &ctx); }
            input::stop();
            require(input::result().ok, "the committed tape did not replay to its end");
            std::filesystem::remove(committed);

            // The exchange is strict: a record the history does not hold is a sticky session failure, never a physical fallback.
            std::filesystem::remove(committed, ignored);
            server.history.clear();
            require(input::start_session(committed, identity, 0, &server), "cannot restart the session");
            MEM_H(0, address(tick)) = 0;
            const auto before_missing = ctx;
            require(sk2_input_begin(rdram, &ctx) == 0, "a missing history frame fell back to physical input");
            require(std::memcmp(&ctx, &before_missing, sizeof(ctx)) == 0, "a failed session exchange altered guest registers");
            require(input::error() == "rollback session history has no frame for the requested tick", "the missing-frame failure has the wrong text");
            require(!input::session_commit(frames[0]), "a failed session accepted a commit");
            input::stop();
            require(!input::result().ok, "a failed session marked complete");
            std::filesystem::remove(committed, ignored);

            // A non-canonical confirmed record is refused (and fails the session): the tape never holds one.
            require(input::start_session(committed, identity, 0, &server), "cannot restart the session for the commit refusal");
            auto malformed = frames[0];
            malformed.present_mask = 0x1F;
            require(!input::session_commit(malformed) && !input::session_commit(frames[0]), "a malformed record was committed");
            input::stop();
            require(!input::result().ok, "a session with a refused commit marked complete");
            std::filesystem::remove(committed, ignored);
            // A tick that does not follow the cursor is a mismatch, like replay's.
            server.history = {frames[0], frames[1]};
            require(input::start_session(committed, identity, 0, &server), "cannot restart the session for the tick check");
            MEM_H(0, address(tick)) = 1;
            require(sk2_input_begin(rdram, &ctx) == 0, "a tick that skips the cursor was served");
            input::stop();
            require(!input::result().ok, "a tick mismatch marked the session complete");
            std::filesystem::remove(committed, ignored);
        }

        require(input::start_replay(path, identity, false, 0), "cannot restart replay for tick validation");
        MEM_H(0, address(tick)) = 1;
        const auto before_error = ctx;
        require(sk2_input_begin(rdram, &ctx) == 0, "tick mismatch fell back to physical input");
        require(std::memcmp(&ctx, &before_error, sizeof(ctx)) == 0, "failed exchange altered guest registers");
        input::stop();
        require(!input::result().ok, "failed replay marked complete");
        std::filesystem::remove(path);
        std::cout << "input boundary tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        input::stop();
        std::filesystem::remove(path);
        std::cerr << "input boundary test: " << error.what() << '\n';
        return 1;
    }
}
