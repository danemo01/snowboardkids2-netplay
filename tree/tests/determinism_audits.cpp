#include "sk2_determinism.hpp"
#include "sk2_determinism_audit_bridge.hpp"
#include "sk2_input.hpp"
#include "sk2_input_bridge.hpp"
#include "json/json.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <new>
#include <stdexcept>
#include <thread>
#include <vector>

thread_local bool audit_count_allocations = false;
thread_local std::size_t audit_allocations = 0;
thread_local bool audit_control_thread = false;
std::atomic<bool> audit_fail_writer_allocation{false};
std::atomic<bool> audit_block_writer_allocation{false};
std::atomic<bool> audit_writer_blocked{false};
void* operator new(std::size_t size) {
    if (audit_count_allocations) ++audit_allocations;
    if (!audit_control_thread) {
        if (audit_block_writer_allocation.load(std::memory_order_acquire)) {
            audit_writer_blocked.store(true, std::memory_order_release);
            while (audit_block_writer_allocation.load(std::memory_order_acquire))
                std::this_thread::yield();
        }
        if (audit_fail_writer_allocation.exchange(false, std::memory_order_relaxed))
            throw std::bad_alloc();
    }
    if (void* pointer = std::malloc(size ? size : 1)) return pointer;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

namespace det = sk2::determinism;
using nlohmann::json;
namespace {
struct WriterAllocationGate {
    WriterAllocationGate() {
        audit_writer_blocked.store(false, std::memory_order_relaxed);
        audit_block_writer_allocation.store(true, std::memory_order_release);
    }
    void release() noexcept { audit_block_writer_allocation.store(false, std::memory_order_release); }
    ~WriterAllocationGate() { release(); }
};
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
gpr at(std::uint32_t value) { return static_cast<gpr>(static_cast<std::int32_t>(value)); }
std::vector<json> load(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::vector<json> records;
    std::string line;
    while (std::getline(file, line)) records.push_back(json::parse(line));
    return records;
}
void verify_integrity(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::uint64_t hash = UINT64_C(14695981039346656037), seq = 0;
    std::string line;
    json footer;
    while (std::getline(file, line)) {
        const auto record = json::parse(line);
        const auto type = record.at("type");
        if (type == "input_before" || type == "input_after" || type == "delivery") {
            require(record.at("seq") == seq++, "audit serialization sequence skipped");
            line += '\n';
            for (const unsigned char byte : line) hash = (hash ^ byte) * UINT64_C(1099511628211);
        } else if (type == "end") footer = record;
    }
    char expected[32];
    std::snprintf(expected, sizeof(expected), "fnv1a64:%016llx", static_cast<unsigned long long>(hash));
    require(footer.at("audits").at("hash") == expected, "audit byte integrity incorrect");
    require(footer.at("audits").at("records") == seq, "audit footer count incorrect");
}
void clock_cases() {
    det::AuditClock clock;
    require(clock.prepare(0) && clock.end(0), "first input boundary rejected");
    clock.frame = 65534;
    require(clock.prepare(65535) && clock.end(65535), "last u16 tick rejected");
    require(clock.prepare(0) && clock.end(0) && clock.frame == 65536, "u16 wrap reset absolute clock");
    require(!clock.prepare(2), "skipped guest tick accepted");
    det::AuditClock duplicate;
    require(duplicate.prepare(0), "first prepare rejected");
    require(!duplicate.prepare(1), "unpaired prepare accepted");
}
} // namespace

int main() {
    audit_control_thread = true;
    const auto prefix = std::filesystem::temp_directory_path() /
        ("sk2-audits-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto trace = prefix.string() + ".jsonl";
    const auto bad = prefix.string() + "-bad.jsonl";
    const auto overflow = prefix.string() + "-overflow.jsonl";
    const auto fault = prefix.string() + "-writer-fault.jsonl";
    try {
        clock_cases();
        std::vector<std::uint8_t> memory(1024 * 1024);
        auto* rdram = memory.data();
        det::Metadata metadata;
        metadata.audits = true;
        metadata.events = true;
        require(det::start(trace, metadata), "audit recorder did not start");
        require(!sk2::input::active(), "audit-only test unexpectedly has a tape");
        recomp_context ctx{};
        for (unsigned frame = 0; frame < 3; ++frame) {
            MEM_H(0, at(0x8009ADE0)) = frame;
            MEM_B(0, at(0x8008FE8E)) = 15;
            MEM_B(0, at(0x800A9018)) = 11;
            MEM_B(0, at(0x800A1C98)) = 1;
            MEM_H(0, at(0x8008FE8C)) = 14;
            for (unsigned port = 0; port < 4; ++port) {
                const auto pad = at(0x800A1C08 + port * 6);
                MEM_H(0, pad) = frame == 2 ? 0 : (0x8000 >> port);
                MEM_B(2, pad) = static_cast<int>(port) * 60 - 90;
                MEM_B(3, pad) = 90 - static_cast<int>(port) * 60;
                MEM_B(4, pad) = port == 2 ? 8 : 0;
            }
            det::prepare_input_audit(rdram);
            ctx.r2 = frame == 1 ? static_cast<gpr>(-1) : 0;
            const auto before_ctx = ctx;
            const auto before_memory = memory;
            require(sk2_input_begin(rdram, &ctx) == 1, "audit-only input rejected");
            require(memory == before_memory && ctx.r2 == before_ctx.r2, "audit changed input state");
            // Represent guest-derived state at the real epilogue. Distinct
            // values on every port expose stale snapshots and slot aliasing.
            for (unsigned port = 0; port < 4; ++port) {
                MEM_B(port, at(0x800AB048)) = frame == 2 ? 0 : 20 + port;
                MEM_B(port, at(0x800AB044)) = frame == 2 ? 0 : -20 - static_cast<int>(port);
                MEM_W(port * 4, at(0x800AB1A0)) = frame ? (0x8000 >> port) : 0;
                MEM_W(port * 4, at(0x800AB050)) = frame == 2 ? 0 : (0x8000 >> port);
                MEM_W(port * 4, at(0x800AFF10)) = frame == 0 ? (0x8000 >> port) : 0;
                MEM_W(port * 4, at(0x800AB0A8)) = frame == 0 ? (0x8000 >> port) : 0;
                MEM_B(port, at(0x8008FE94)) = frame == 2 ? 0 : frame + 1;
            }
            if (frame != 1) MEM_B(0, at(0x800A1C98)) = 0;
            const auto epilogue = memory;
            sk2_input_end(rdram, &ctx);
            require(memory == epilogue, "audit epilogue changed guest state");
            det::Audit delivery{det::AuditKind::delivery};
            det::stamp_audit(rdram, delivery);
            delivery.delivery().message = 0x80000000u + frame;
            det::record_audit(delivery);
        }
        det::stop();
        require(det::complete(), "no-race audit-only recording incomplete");
        const auto records = load(trace);
        require(records.front().at("version") == 4, "audit format not versioned");
        require(records.back().at("ticks") == 0 && records.back().at("complete") == true,
                "no-race audit file rejected");
        require(records.back().at("audits").at("input_before") == 3 &&
                records.back().at("audits").at("input_after") == 3, "input pairs missing");
        for (unsigned frame = 0; frame < 3; ++frame) {
            const auto& before = records[1 + frame * 3];
            const auto& after = records[2 + frame * 3];
            require(before.at("frame") == frame && after.at("guest_tick") == frame, "absolute alignment incorrect");
            require(before.at("fresh") == (frame != 1), "stale/fresh semantics lost");
            require(before.at("physical").at("pending") == 1, "fresh receive fabricated pending=0");
            require(after.at("physical").at("pending") == (frame == 1 ? 1 : 0), "post pending not actual byte");
            for (unsigned port = 0; port < 4; ++port) {
                require(before.at("pads")[port][1] == static_cast<int>(port) * 60 - 90, "raw signed axis lost");
                require(after.at("derived")[port][0] == (frame == 2 ? 0 : 20 + port), "derived slot/phase incorrect");
                require(after.at("derived")[port][2] == (frame == 2 ? 0 : (0x8000 >> port)), "held/release lost");
                require(after.at("derived")[port][6] == (frame == 2 ? 0 : frame + 1), "repeat counter lost");
            }
        }
        verify_integrity(trace);
        // A restore record is a marker between audits: not an audit, not counted or hashed, and the file becomes version 5.
        const auto restored = prefix.string() + "-restore.jsonl";
        require(det::restore_marker_available(), "with no recorder running a restore needs no marker channel");
        {
            det::Metadata plain;
            plain.events = true;
            require(det::start(restored, plain), "restore fixture without audits did not start");
            require(!det::restore_marker_available() && !det::record_restore(1, 2),
                "a log without audits accepted a restore marker");
            det::stop();
            for (const auto& record : load(restored)) require(record.at("type") != "restore", "restore written without audits");
            std::filesystem::remove(restored);
        }
        require(det::start(restored, metadata), "restore fixture did not start");
        require(det::restore_marker_available(), "an audit log has no restore marker channel");
        det::Audit message{det::AuditKind::delivery};
        message.phase = det::AuditPhase::post_input;
        message.delivery().message = 1;
        det::record_audit(message);
        require(det::record_restore(7, 31), "restore marker was not queued");
        require(!det::record_frontier(7, 31) && !det::record_checkpoint(7, 31), "a version 4/5 log accepted a version 6 record");
        message.delivery().message = 2;
        det::record_audit(message);
        det::stop();
        const auto restore_records = load(restored);
        require(restore_records.front().at("version") == 5, "a log with a restore record is not version 5");
        unsigned restore_lines = 0;
        for (std::size_t index = 0; index < restore_records.size(); ++index) {
            if (restore_records[index].at("type") != "restore") continue;
            ++restore_lines;
            require(restore_records[index] == json({{"type", "restore"}, {"completed", 7}, {"logical_vis", 31}}),
                "restore record shape changed");
            require(index > 0 && restore_records[index - 1].at("type") == "delivery" &&
                    restore_records[index + 1].at("type") == "delivery",
                "restore record is not between the audits queued around it");
        }
        require(restore_lines == 1, "restore record count incorrect");
        require(restore_records.back().at("audits").at("records") == 2, "a restore record was counted as an audit");
        verify_integrity(restored); // sequence numbers and the audit hash skip the marker
        std::filesystem::remove(restored);

        // Version 6 (Metadata::checkpoint, i.e. SK2_CHECKPOINT=1 with audits): frontier/checkpoint/restore boundary records.
        // They share the audit ring's producer order, consume no seq, are neither hashed nor counted, and the header says
        // version 6 from its first byte (no late patch).
        const auto raw_lines = [](const std::filesystem::path& path) {
            std::ifstream file(path);
            std::vector<std::string> lines;
            std::string line;
            while (std::getline(file, line)) lines.push_back(line);
            return lines;
        };
        const auto input_pair = [](std::uint64_t frame) {
            det::Audit before{det::AuditKind::input_before};
            before.phase = det::AuditPhase::pre_input;
            before.frame = frame;
            before.guest_tick = static_cast<std::uint16_t>(frame);
            det::record_audit(before);
            det::Audit after{det::AuditKind::input_after};
            after.phase = det::AuditPhase::post_input;
            after.frame = frame;
            after.guest_tick = static_cast<std::uint16_t>(frame);
            det::record_audit(after);
        };
        const auto send = [](std::uint32_t message) {
            det::Audit audit{det::AuditKind::delivery};
            audit.phase = det::AuditPhase::post_input;
            audit.delivery().message = message;
            det::record_audit(audit);
        };
        det::Metadata checkpointing = metadata;
        checkpointing.checkpoint = true;
        {
            const auto v6 = prefix.string() + "-v6.jsonl";
            require(!det::record_frontier(0, 1) && !det::record_checkpoint(0, 1),
                "a boundary record was accepted with no recorder and no announcement");
            // The recorder starts at the first input prepare, after the first paused frontier: records requested before that
            // are held and written first, in order.
            det::expect_checkpoint_log();
            require(det::record_frontier(0, 1) && det::record_checkpoint(0, 1), "a boundary record before the start was not held");
            require(det::start(v6, checkpointing), "the version 6 fixture did not start");
            input_pair(0);
            send(1);
            require(det::record_frontier(1, 3) && det::record_checkpoint(1, 3), "frontier/checkpoint were not queued");
            send(2);
            require(det::record_restore(1, 3) && det::record_frontier(1, 3), "restore/frontier were not queued");
            send(3);
            input_pair(1);
            det::stop();
            require(det::complete(), "the version 6 recording is incomplete");
            const auto lines = raw_lines(v6);
            const std::vector<std::string> types = {"header", "frontier", "checkpoint", "input_before", "input_after", "delivery",
                "frontier", "checkpoint", "delivery", "restore", "frontier", "delivery", "input_before", "input_after", "end"};
            require(lines.size() == types.size(), "the version 6 log has the wrong number of records");
            for (std::size_t index = 0; index < lines.size(); ++index)
                require(json::parse(lines[index]).at("type") == types[index], "the version 6 log has records in the wrong order");
            require(json::parse(lines[0]).at("version") == 6, "a checkpoint log is not version 6 from the start");
            // Exact text and key order of the boundary records.
            require(lines[1] == "{\"type\":\"frontier\",\"completed\":0,\"logical_vis\":1}" &&
                    lines[2] == "{\"type\":\"checkpoint\",\"completed\":0,\"logical_vis\":1}" &&
                    lines[6] == "{\"type\":\"frontier\",\"completed\":1,\"logical_vis\":3}" &&
                    lines[7] == "{\"type\":\"checkpoint\",\"completed\":1,\"logical_vis\":3}" &&
                    lines[9] == "{\"type\":\"restore\",\"completed\":1,\"logical_vis\":3}" &&
                    lines[10] == "{\"type\":\"frontier\",\"completed\":1,\"logical_vis\":3}", "boundary record text changed");
            // The ordering guarantee: a restore is followed at once by its frontier, a checkpoint follows its frontier at once.
            require(json::parse(lines[10]).at("completed") == json::parse(lines[9]).at("completed") &&
                    json::parse(lines[6]).at("completed") == json::parse(lines[7]).at("completed"),
                "boundary records do not pair up");
            // Not audits: contiguous seq over the seven real audit records, the hash and the footer skip the boundaries.
            const auto footer = json::parse(lines.back());
            require(footer.at("audits").at("records") == 7 && footer.at("audits").at("input_before") == 2 &&
                    footer.at("audits").at("input_after") == 2 && footer.at("audits").at("deliveries") == 3,
                "boundary records were counted as audits");
            verify_integrity(v6);
            std::filesystem::remove(v6);
        }
        {   // More held requests than the holding list takes: the recorder's fail-closed error path, never silent loss.
            const auto held = prefix.string() + "-held.jsonl";
            det::expect_checkpoint_log();
            for (std::uint64_t index = 0; index < 64; ++index) require(det::record_frontier(index, index), "a held record was refused early");
            require(!det::record_frontier(64, 64), "a held record beyond the holding list was accepted");
            require(det::start(held, checkpointing), "the overflow fixture did not start");
            det::stop();
            require(!det::complete() && load(held).back().at("complete") == false, "lost held records did not make the recording incomplete");
            std::filesystem::remove(held);
        }
        {   // A log that is not a checkpoint log drops held frontier/checkpoint records but keeps a restore (version 5).
            const auto legacy = prefix.string() + "-legacy.jsonl";
            det::expect_checkpoint_log();
            require(det::record_frontier(5, 6) && det::record_restore(5, 6), "held records were refused");
            require(det::start(legacy, metadata), "the legacy fixture did not start");
            input_pair(0);
            det::stop();
            const auto legacy_lines = raw_lines(legacy);
            unsigned boundaries = 0;
            for (const auto& line : legacy_lines) {
                const auto type = json::parse(line).at("type");
                require(type != "frontier" && type != "checkpoint", "a version 4/5 log carries a version 6 record");
                if (type == "restore") ++boundaries;
            }
            require(boundaries == 1 && json::parse(legacy_lines[0]).at("version") == 5, "a held restore did not make a version 5 log");
            std::filesystem::remove(legacy);
        }
        {   // Race and tick numbering is assigned by the producer in record() and travels in the pairing state, so a restore
            // relabels exactly as a fresh run would, also across a race entry or exit. Output without a restore is unchanged.
            const auto numbered = prefix.string() + "-numbering.jsonl";
            using Step = std::pair<std::uint32_t, bool>; // (global_tick, race_active); the first inactive call ends a race
            using Steps = std::vector<Step>;
            const auto sample = [](const Step& step) {
                det::Sample value;
                value.global_tick = step.first;
                value.absolute_frame = step.first;
                value.race_active = step.second ? 1 : 0;
                return value;
            };
            struct Label { std::uint64_t race, tick, global_tick; bool operator==(const Label&) const = default; };
            // The labels the writer-side numbering of the previous format gave a stream of samples (the executable spec of
            // "output unchanged"): a race entry starts the next race at tick 0.
            const auto reference = [](const Steps& steps) {
                std::vector<Label> labels;
                bool in_race = false, have_race = false;
                std::uint64_t race = 0, tick = 0;
                for (const auto& [global_tick, active] : steps) {
                    if (!active) { in_race = false; continue; }
                    if (!in_race) {
                        if (have_race) ++race;
                        have_race = true;
                        in_race = true;
                        tick = 0;
                    }
                    labels.push_back({race, tick++, global_tick});
                }
                return labels;
            };
            // Records `before`, takes the pairing state, records `after` (branch A), then optionally restores it and records
            // `after` again (branch B). Returns the labels of the tick records written and their raw lines.
            struct Written { std::vector<Label> labels; std::vector<std::string> lines; };
            const auto run = [&](const Steps& before, const Steps& after, bool restore) {
                require(det::start(numbered, metadata), "numbering fixture did not start");
                input_pair(0); // an audited log needs one input pair to be complete
                for (const auto& step : before) det::record(sample(step));
                const auto saved = det::pairing_get();
                for (const auto& step : after) det::record(sample(step));
                if (restore) {
                    det::pairing_set(saved);
                    require(det::record_restore(1, 1), "restore marker was not queued");
                    for (const auto& step : after) det::record(sample(step));
                }
                det::stop();
                require(det::complete(), "numbering fixture recording incomplete");
                Written written;
                for (const auto& line : raw_lines(numbered)) {
                    const auto record = json::parse(line);
                    if (record.at("type") != "tick") continue;
                    written.labels.push_back({record.at("race").get<std::uint64_t>(), record.at("tick").get<std::uint64_t>(),
                                              record.at("global_tick").get<std::uint64_t>()});
                    written.lines.push_back(line);
                }
                std::filesystem::remove(numbered);
                return written;
            };
            const Steps first_race = {{1, true}, {2, true}, {3, true}, {4, false}, {5, false}};
            const Steps later = {{10, true}, {11, true}, {12, true}, {13, false}, {20, true}, {21, true}, {22, false}};
            const auto join = [](Steps head, const Steps& tail) {
                head.insert(head.end(), tail.begin(), tail.end());
                return head;
            };
            // No restore: identical to the previous numbering, race by race.
            const auto plain = run(first_race, later, false);
            require(plain.labels == reference(join(first_race, later)) && plain.labels.size() == 8 &&
                    plain.labels[3] == Label{1, 0, 10} && plain.labels[6] == Label{2, 0, 20} && plain.labels[7] == Label{2, 1, 21},
                    "numbering changed without a restore");
            // Case 1: the checkpoint lies between two races; the restored branch starts race 1 again, not race 2.
            // Case 2: the checkpoint lies inside race 1; the restored branch continues race 1 at the tick it had reached.
            // Case 3: the checkpoint precedes the first race (the recorder has numbered nothing yet).
            const Steps none, in_race_head = join(first_race, {{10, true}, {11, true}}),
                in_race_tail = {{12, true}, {13, false}, {20, true}, {21, true}, {22, false}}, everything = join(first_race, later);
            struct Case { const Steps& before; const Steps& after; };
            for (const Case& test : {Case{first_race, later}, Case{in_race_head, in_race_tail}, Case{none, everything}}) {
                const auto restored = run(test.before, test.after, true);
                const auto original = reference(join(test.before, test.after));
                const auto head = reference(test.before).size(), branch = original.size() - head;
                require(restored.labels.size() == head + 2 * branch, "a branch was lost or duplicated");
                auto expected = original;
                expected.insert(expected.end(), original.end() - branch, original.end());
                require(restored.labels == expected, "a restored branch is not labelled as a fresh run labels it");
                // Byte for byte: the restored branch's tick records equal the original branch's.
                for (std::size_t index = 0; index < branch; ++index)
                    require(restored.lines[head + index] == restored.lines[head + branch + index],
                            "a restored branch's tick records differ from the original branch");
            }
            // Case 2 spelled out: the original branch continues race 1 at tick 2, then starts race 2; so does the restored one.
            const auto spelled = run(in_race_head, in_race_tail, true);
            require(spelled.labels.size() == 11 && spelled.labels[5] == Label{1, 2, 12} && spelled.labels[6] == Label{2, 0, 20} &&
                    spelled.labels[7] == Label{2, 1, 21} && spelled.labels[8] == Label{1, 2, 12} &&
                    spelled.labels[9] == Label{2, 0, 20} && spelled.labels[10] == Label{2, 1, 21},
                    "a restore inside a race did not continue its numbering");
        }
        require(det::start(bad, metadata), "clock error fixture start failed");
        det::Audit invalid;
        invalid.phase = det::AuditPhase::pre_input;
        invalid.guest_tick = 1;
        det::record_audit(invalid);
        det::stop();
        require(!det::complete(), "invalid guest projection marked complete");
        require(load(bad).back().at("audits").at("clock_errors") == 1, "clock failure not explicit");
        require(det::start(overflow, metadata), "overflow fixture start failed");
        {
            WriterAllocationGate gate;
            det::Audit saturation;
            saturation.phase = det::AuditPhase::pre_input;
            det::record_audit(saturation);
            saturation.kind = det::AuditKind::input_after;
            saturation.phase = det::AuditPhase::post_input;
            det::record_audit(saturation);
            for (unsigned i = 0; i < 1000 && !audit_writer_blocked.load(std::memory_order_acquire); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            require(audit_writer_blocked.load(std::memory_order_acquire), "writer allocation gate not reached");
            saturation = det::Audit{det::AuditKind::delivery};
            saturation.phase = det::AuditPhase::post_input;
            audit_allocations = 0;
            audit_count_allocations = true;
            for (unsigned i = 0; i < 65536 && det::audits_enabled(); ++i) {
                saturation.delivery().message = i;
                det::record_audit(saturation);
            }
            audit_count_allocations = false;
            gate.release();
        }
        det::stop();
        require(audit_allocations == 0, "bounded audit producer allocated");
        require(!det::complete() && load(overflow).back().at("audits").at("overflow") == true,
                "capture overflow not explicit");
        verify_integrity(overflow);
        require(det::set_input_provenance("{\"mode\":\"record\"}"), "writer fault provenance failed");
        require(det::start(fault, metadata), "writer fault fixture start failed");
        audit_fail_writer_allocation.store(true, std::memory_order_relaxed);
        det::Audit pair;
        pair.phase = det::AuditPhase::pre_input;
        det::record_audit(pair);
        pair.kind = det::AuditKind::input_after;
        pair.phase = det::AuditPhase::post_input;
        det::record_audit(pair);
        for (unsigned i = 0; i < 1000 && det::enabled(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        require(!det::enabled(), "writer allocation failure did not disable capture");
        require(det::set_input_result("{\"complete\":false}"), "writer fault final provenance failed");
        det::stop();
        const auto fault_records = load(fault);
        require(!det::complete() && fault_records.back().at("complete") == false &&
                fault_records.back().at("input").at("complete") == false,
                "writer failure lost final tape result or advertised completion");
        det::set_input_provenance("");
        det::set_input_result("");
        std::filesystem::remove(trace);
        std::filesystem::remove(bad);
        std::filesystem::remove(overflow);
        std::filesystem::remove(fault);
        std::cout << "input audit tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        audit_fail_writer_allocation.store(false, std::memory_order_relaxed);
        audit_block_writer_allocation.store(false, std::memory_order_release);
        audit_count_allocations = false;
        det::stop();
        std::cerr << "input audit test: " << error.what() << '\n';
        return 1;
    }
}
