#include "sk2_determinism.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <new>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

// Observe the actual producer without adding test hooks to the recorder.
thread_local bool count_allocations = false;
thread_local std::size_t producer_allocations = 0;
constexpr std::size_t never_fail_allocation = std::numeric_limits<std::size_t>::max();
thread_local std::size_t allocations_until_failure = never_fail_allocation;

void* operator new(std::size_t size) {
    if (count_allocations) ++producer_allocations;
    if (allocations_until_failure != never_fail_allocation) {
        if (allocations_until_failure == 0) {
            allocations_until_failure = never_fail_allocation;
            throw std::bad_alloc();
        }
        --allocations_until_failure;
    }
    if (void* pointer = std::malloc(size == 0 ? 1 : size)) return pointer;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

namespace {
namespace det = sk2::determinism;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

struct TemporaryDirectory {
    std::filesystem::path path;
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned i = 0; i < 100; ++i) {
            path = std::filesystem::temp_directory_path() /
                ("sk2-determinism-" + std::to_string(stamp) + "-" + std::to_string(i));
            if (std::filesystem::create_directory(path)) return;
        }
        throw std::runtime_error("cannot create temporary directory");
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

std::string load(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good(), "cannot read recorder output");
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::vector<std::string> lines(std::string_view text) {
    std::istringstream stream{std::string(text)};
    std::vector<std::string> result;
    std::string line;
    while (std::getline(stream, line)) result.push_back(line);
    return result;
}

det::Metadata metadata(bool events = false) {
    det::Metadata result;
    result.build_hash = "synthetic-build";
    result.rom_hash = "synthetic-rom";
    result.mods_hash = "synthetic-mods";
    result.build_version = "fixture-\"\\\n\t\b\f\r";
    result.build_version += '\0';
    result.build_version += '\x01';
    result.build_version += "-\xc3\xa9";
    result.architecture = "test-architecture";
    result.compiler = "C++20 fixture compiler";
    result.rounding_mode = -1;
    result.events = events;
    return result;
}

std::size_t count_words(const det::Sample& sample) {
    return det::race_fields.size() + sample.racer_count * det::player_fields.size() +
        sample.projectile_count * det::projectile_fields.size();
}

det::Sample synthetic(std::uint32_t racers = 2, std::uint32_t projectiles = 1) {
    det::Sample sample;
    sample.global_tick = 123;
    sample.race_active = 1;
    sample.racer_count = racers;
    sample.projectile_count = projectiles;
    for (std::size_t i = 0; i < count_words(sample); ++i) {
        sample.values[i] = static_cast<std::uint32_t>(i * 0x10203u) ^ 0x80000000u;
    }
    for (std::size_t i = 0; i < det::race_fields.size(); ++i) {
        const auto name = det::race_fields[i].name;
        if (name == "racers" || name == "active_players") sample.values[i] = racers;
        if (name == "active_count") sample.values[i] = projectiles;
        if (name == "human_players") sample.values[i] = std::min(racers, 4u);
    }
    for (std::uint32_t racer = 0; racer < racers; ++racer) {
        for (std::size_t i = 0; i < det::player_fields.size(); ++i) {
            if (det::player_fields[i].name == "player_index") {
                sample.values[det::race_fields.size() + racer * det::player_fields.size() + i] = racer;
            }
        }
    }
    return sample;
}

det::Event synthetic_event(std::uint32_t kind, std::uint32_t tick) {
    det::Event event;
    event.kind = kind;
    std::uint32_t value = 0x80000000u;
#define SK2_DET_EVENT_FIXTURE_FIELD(name) event.name = value++;
    SK2_DET_EVENT_FIELDS(SK2_DET_EVENT_FIXTURE_FIELD)
#undef SK2_DET_EVENT_FIXTURE_FIELD
    event.global_tick = tick;
    event.task = 0x80001000u;
    event.asset = 0x80500000u;
    event.refs = UINT32_MAX;
    return event;
}

void mutate_group(det::Sample& sample, std::string_view group) {
    for (std::size_t i = 0; i < det::race_fields.size(); ++i) {
        if (det::race_fields[i].group == group) {
            sample.values[i] ^= 0xffffffffu;
            return;
        }
    }
    throw std::runtime_error("fixture mutation group absent from race schema");
}

// This mode writes real production-format artifacts for the Python CLI tests.
void fixture(const std::filesystem::path& path, std::string_view variant) {
    require(variant == "same" || variant == "inputs" || variant == "rng" ||
            variant == "short" || variant == "inactive" || variant == "malformed" ||
            variant == "events", "unknown fixture variant");
    const bool events = variant == "events";
    require(det::start(path, metadata(events)), "fixture recorder start failed");
    require(det::events_enabled() == events, "event opt-in state incorrect");
    det::Sample inactive;
    auto sample = synthetic();
    producer_allocations = 0;
    count_allocations = true;
    det::record(inactive);
    if (events) {
        det::record_event(synthetic_event(SK2_DET_EVENT_cache_hit, 120));
        det::record_event(synthetic_event(SK2_DET_EVENT_cache_miss, 120));
    } else {
        det::record_event(det::Event{}); // Opted-out events, even invalid ones, are ignored.
    }
    if (variant != "inactive") {
        det::record(sample);
        if (events) {
            det::record_event(synthetic_event(SK2_DET_EVENT_cache_release, 123));
            det::record_event(synthetic_event(SK2_DET_EVENT_cache_evict, 123));
            det::record_event(synthetic_event(SK2_DET_EVENT_dma_unlock, 123));
        }
        if (variant == "inputs" || variant == "rng") mutate_group(sample, variant);
        // Deliberately repeat global_tick, as paused logic samples still count.
        det::record(sample);
        det::record(inactive);
        if (events) {
            det::record_event(synthetic_event(SK2_DET_EVENT_task_create, 200));
            det::record_event(synthetic_event(SK2_DET_EVENT_task_state, 200));
            det::record_event(synthetic_event(SK2_DET_EVENT_task_callback, 200));
            det::record_event(synthetic_event(SK2_DET_EVENT_task_dispatch, 200));
        }
        sample.global_tick = 201;
        det::record(sample);
        if (variant != "short") {
            sample.global_tick = 202;
            det::record(sample);
        }
        if (events) {
            det::record(inactive);
            det::record_event(synthetic_event(SK2_DET_EVENT_task_cleanup, 203));
            det::record_event(synthetic_event(SK2_DET_EVENT_cache_snapshot, 203));
        }
        if (variant == "malformed") {
            sample.error = 1;
            det::record(sample);
        }
    }
    count_allocations = false;
    det::stop();
    require(producer_allocations == 0, "producer allocated memory");
    require(!det::enabled(), "recorder remained enabled after stop");
    require(!det::events_enabled(), "event recorder remained enabled after stop");
    require(det::complete() == (variant != "inactive" && variant != "malformed"),
            "fixture completeness status incorrect");
}

std::vector<std::uint32_t> values(const std::string& tick) {
    const auto start = tick.find("\"values\":[");
    require(start != std::string::npos, "tick values missing");
    const auto end = tick.find(']', start);
    require(end != std::string::npos, "tick values unterminated");
    std::istringstream stream(tick.substr(start + 10, end - (start + 10)));
    std::vector<std::uint32_t> result;
    std::string number;
    while (std::getline(stream, number, ',')) {
        const auto value = std::stoull(number);
        require(value <= UINT32_MAX, "value exceeded uint32");
        result.push_back(static_cast<std::uint32_t>(value));
    }
    return result;
}

void check_hashes(const std::string& tick, const det::Sample& sample) {
    // Independent byte-array FNV reference: raw word bits in network order.
    const std::string_view group_names[] = {
        "configuration", "inputs", "rng", "physics", "progression", "items", "projectiles"
    };
    for (auto group : group_names) {
        std::uint64_t hash = UINT64_C(14695981039346656037);
        std::size_t offset = 0;
        bool present = false;
        auto fields = [&](const auto& descriptors, std::uint32_t instances) {
            for (const auto& descriptor : descriptors) {
                if (descriptor.group == group) present = true;
            }
            for (std::uint32_t instance = 0; instance < instances; ++instance) {
                for (const auto& descriptor : descriptors) {
                    const auto word = sample.values[offset++];
                    if (descriptor.group != group) continue;
                    const unsigned char bytes[] = {
                        static_cast<unsigned char>(word >> 24),
                        static_cast<unsigned char>(word >> 16),
                        static_cast<unsigned char>(word >> 8),
                        static_cast<unsigned char>(word)
                    };
                    for (auto byte : bytes) {
                        hash = (hash ^ byte) * UINT64_C(1099511628211);
                    }
                }
            }
        };
        fields(det::race_fields, 1);
        fields(det::player_fields, sample.racer_count);
        fields(det::projectile_fields, sample.projectile_count);
        if (!present) continue;
        char hexadecimal[17];
        constexpr char digits[] = "0123456789abcdef";
        hexadecimal[16] = '\0';
        for (int i = 15; i >= 0; --i) {
            hexadecimal[i] = digits[hash & 15];
            hash >>= 4;
        }
        require(tick.find("\"" + std::string(group) + "\":\"" + hexadecimal + "\"") !=
                std::string::npos, "group hash differs from reference");
    }
}

void test_normal(const std::filesystem::path& directory) {
    const auto path = directory / "normal.ndjson";
    fixture(path, "same");
    const auto text = load(path);
    const auto records = lines(text);
    require(records.size() == 6, "inactive samples were written or ticks lost");
    require(records[0].find("\"format\":\"sk2-determinism\"") != std::string::npos,
            "header format missing");
    require(records[0].find("\"version\":1,") != std::string::npos &&
            records[0].find("\"events\":") == std::string::npos,
            "opted-out recorder changed the v1 header");
    const auto escaped_metadata = std::string(R"(fixture-\"\\\n\t\b\f\r\u0000\u0001-)") + "\xc3\xa9";
    require(records[0].find(escaped_metadata) != std::string::npos, "metadata JSON escaping failed");
    require(records[0].find("\"rounding_mode\":-1") != std::string::npos,
            "signed platform metadata changed");
    for (const auto& field : det::race_fields) {
        require(records[0].find("\"name\":\"" + std::string(field.name) + "\"") !=
                std::string::npos, "race schema descriptor missing");
    }
    for (const auto& field : det::player_fields) {
        require(records[0].find("\"name\":\"" + std::string(field.name) + "\"") !=
                std::string::npos, "player schema descriptor missing");
    }
    for (const auto& field : det::projectile_fields) {
        require(records[0].find("\"name\":\"" + std::string(field.name) + "\"") !=
                std::string::npos, "projectile schema descriptor missing");
    }
    require(records[1].find("\"race\":0,\"tick\":0,\"global_tick\":123") != std::string::npos,
            "first race did not start at zero");
    require(records[2].find("\"race\":0,\"tick\":1,\"global_tick\":123") != std::string::npos,
            "paused tick was not recorded");
    require(records[3].find("\"race\":1,\"tick\":0,\"global_tick\":201") != std::string::npos,
            "inactive transition did not reset race tick");
    require(records[4].find("\"race\":1,\"tick\":1") != std::string::npos,
            "second race tick sequence incorrect");
    require(records.back() == "{\"type\":\"end\",\"ticks\":4,\"complete\":true}",
            "normal footer incorrect");
    const auto expected = synthetic();
    const auto actual = values(records[1]);
    require(actual.size() == count_words(expected), "unused sample capacity serialized");
    require(std::equal(actual.begin(), actual.end(), expected.values.begin()),
            "recorded raw bit patterns changed");
    check_hashes(records[1], expected);
    det::stop();
    require(det::complete(), "repeated stop lost complete status");
}

void test_counts(const std::filesystem::path& directory) {
    for (bool maximum : {false, true}) {
        const auto path = directory / (maximum ? "maximum.ndjson" : "zero-entities.ndjson");
        auto sample = synthetic(maximum ? SK2_DET_MAX_RACERS : 0,
                                maximum ? SK2_DET_MAX_PROJECTILES : 0);
        require(det::start(path, metadata()), "count test failed to start");
        det::record(sample);
        det::stop();
        require(det::complete(), "valid entity count rejected");
        const auto records = lines(load(path));
        require(records.size() == 3, "count test output malformed");
        const auto actual = values(records[1]);
        require(actual.size() == count_words(sample), "entity count length incorrect");
        require(std::equal(actual.begin(), actual.end(), sample.values.begin()),
                "maximum sample payload changed");
        check_hashes(records[1], sample);
        if (!maximum) {
            require(records[1].find("\"items\":\"cbf29ce484222325\"") != std::string::npos,
                    "zero-instance group did not retain FNV offset basis");
        }
    }
}

void check_event(const std::string& record, const det::Event& event, std::uint64_t sequence) {
    const char* kind = nullptr;
    switch (event.kind) {
#define SK2_DET_EVENT_EXPECTED_NAME(name, value) case value: kind = #name; break;
        SK2_DET_EVENT_KINDS(SK2_DET_EVENT_EXPECTED_NAME)
#undef SK2_DET_EVENT_EXPECTED_NAME
    }
    require(kind != nullptr, "test expected an invalid event kind");
    std::string expected = "{\"type\":\"event\",\"seq\":" + std::to_string(sequence) +
        ",\"kind\":\"" + kind + "\"";
#define SK2_DET_EVENT_EXPECTED_FIELD(name) \
    expected += ",\"" #name "\":" + std::to_string(event.name);
    SK2_DET_EVENT_FIELDS(SK2_DET_EVENT_EXPECTED_FIELD)
#undef SK2_DET_EVENT_EXPECTED_FIELD
    expected += '}';
    require(record == expected, "event kind, fields, bits, sequence, or record order changed");
}

void test_events(const std::filesystem::path& directory) {
    static_assert(sizeof(det::Event) == 20 * sizeof(std::uint32_t));
    const auto path = directory / "events.ndjson";
    fixture(path, "events");
    const auto records = lines(load(path));
    require(records.size() == 17, "events or ticks were lost while draining");
    require(records[0].find("\"version\":2,") != std::string::npos,
            "event opt-in did not select format version 2");
    std::string schema = "\"events\":{\"version\":1,\"kinds\":{";
#define SK2_DET_EVENT_EXPECTED_KIND(name, value) schema += "\"" #value "\":\"" #name "\",";
    SK2_DET_EVENT_KINDS(SK2_DET_EVENT_EXPECTED_KIND)
#undef SK2_DET_EVENT_EXPECTED_KIND
    schema.pop_back();
    schema += "},\"fields\":[";
#define SK2_DET_EVENT_EXPECTED_SCHEMA_FIELD(name) schema += "\"" #name "\",";
    SK2_DET_EVENT_FIELDS(SK2_DET_EVENT_EXPECTED_SCHEMA_FIELD)
#undef SK2_DET_EVENT_EXPECTED_SCHEMA_FIELD
    schema.pop_back();
    schema += "],\"scope\":";
    require(records[0].find(schema) != std::string::npos, "event schema or declared order changed");
    for (const auto context : {"context only", "recyclable", "first renderFrame",
                               "initial cache snapshot", "USA ROM", "bypass hooks"}) {
        require(records[0].find(context) != std::string::npos, "event scope caveat missing");
    }
    constexpr std::size_t positions[] = {1, 2, 4, 5, 6, 8, 9, 10, 11, 14, 15};
    constexpr std::uint32_t ticks[] = {120, 120, 123, 123, 123, 200, 200, 200, 200, 203, 203};
    for (std::size_t i = 0; i < std::size(positions); ++i) {
        check_event(records[positions[i]], synthetic_event(static_cast<std::uint32_t>(i + 1),
                    ticks[i]), i);
    }
    require(records.back() == "{\"type\":\"end\",\"ticks\":4,\"events\":11,\"complete\":true}",
            "event footer counts incorrect");
    const auto reference = directory / "events-reference.ndjson";
    fixture(reference, "same");
    const auto original = lines(load(reference));
    const std::size_t tick_positions[] = {3, 7, 12, 13};
    for (std::size_t i = 0; i < std::size(tick_positions); ++i) {
        require(records[tick_positions[i]] == original[i + 1],
                "event context changed canonical state records or hashes");
    }
}

void test_event_session_edges(const std::filesystem::path& directory) {
    const auto empty = directory / "events-without-race.ndjson";
    require(det::start(empty, metadata(true)), "event-only recorder start failed");
    const auto event = synthetic_event(SK2_DET_EVENT_cache_snapshot, 120);
    det::record_event(event);
    det::stop();
    auto records = lines(load(empty));
    require(!det::complete() && records.size() == 3, "event-only session did not drain or fail closed");
    check_event(records[1], event, 0);
    require(records.back() ==
            "{\"type\":\"end\",\"ticks\":0,\"events\":1,\"complete\":false,\"reason\":\"no active race ticks recorded\"}",
            "event-only footer changed the active-tick requirement");

    const auto no_events = directory / "v2-without-events.ndjson";
    require(det::start(no_events, metadata(true)), "zero-event recorder start failed");
    det::record(synthetic());
    det::stop();
    records = lines(load(no_events));
    require(det::complete() && records.size() == 3, "zero events invalidated an active-tick session");
    require(records.back() == "{\"type\":\"end\",\"ticks\":1,\"events\":0,\"complete\":true}",
            "zero-event footer missing its event count");
}

void test_event_startup_allocations(const std::filesystem::path& directory) {
    const auto info = metadata(true);
    bool reached_success = false;
    // Fail each startup allocation once, including both rings and the writer
    // thread. Reset injection before inspecting consumer-visible artifacts.
    for (std::size_t fail_after = 0; fail_after < 64; ++fail_after) {
        const auto path = directory / ("events-startup-" + std::to_string(fail_after) + ".ndjson");
        allocations_until_failure = fail_after;
        const bool started = det::start(path, info);
        allocations_until_failure = never_fail_allocation;
        if (started) {
            det::record_event(synthetic_event(SK2_DET_EVENT_cache_snapshot, 120));
            det::record(synthetic());
            det::stop();
            require(det::complete(), "recorder could not recover after startup allocation failures");
            reached_success = true;
            break;
        }
        require(!det::enabled() && !det::events_enabled() && !det::complete(),
                "startup allocation failure retained enabled or complete state");
        if (std::filesystem::exists(path)) {
            const auto records = lines(load(path));
            require(!records.empty(), "late startup failure left empty output");
            require(records.back().find("\"ticks\":0,\"events\":0,\"complete\":false") !=
                    std::string::npos, "late startup failure lost counts or advertised success");
        }
    }
    require(reached_success, "startup allocation sweep never reached a successful start");
}

void test_event_failures(const std::filesystem::path& directory) {
    for (const std::uint32_t kind : {0u, 12u, UINT32_MAX}) {
        const auto path = directory / ("invalid-event-" + std::to_string(kind) + ".ndjson");
        require(det::start(path, metadata(true)), "invalid event test start failed");
        const auto event = synthetic_event(SK2_DET_EVENT_cache_hit, 123);
        det::record(synthetic());
        det::record_event(event);
        auto invalid = event;
        invalid.kind = kind;
        producer_allocations = 0;
        count_allocations = true;
        det::record_event(invalid);
        det::record_event(event);
        det::record(synthetic());
        count_allocations = false;
        require(producer_allocations == 0, "invalid event failure allocated on producer");
        require(!det::enabled() && !det::events_enabled(), "invalid event did not fail closed");
        det::stop();
        require(!det::complete(), "invalid event advertised completeness");
        const auto records = lines(load(path));
        require(records.size() == 4, "valid queued event lost or disabled records serialized");
        check_event(records[2], event, 0);
        require(records.back() ==
                "{\"type\":\"end\",\"ticks\":1,\"events\":1,\"complete\":false,\"reason\":\"malformed event\"}",
                "invalid event footer lost event count or reason");
    }

    const auto malformed = directory / "events-malformed-sample.ndjson";
    require(det::start(malformed, metadata(true)), "event sample failure test start failed");
    det::record_event(synthetic_event(SK2_DET_EVENT_cache_snapshot, 120));
    det::record(synthetic());
    auto invalid = synthetic();
    invalid.race_active = 2;
    det::record(invalid);
    det::stop();
    const auto records = lines(load(malformed));
    require(!det::complete() && records.size() == 4, "sample failure lost queued event context");
    require(records.back().find("\"ticks\":1,\"events\":1,\"complete\":false") !=
            std::string::npos, "sample failure footer lost event count");

    auto info = metadata(true);
    info.compiler = "\xc0\xaf";
    const auto bad_metadata = directory / "events-invalid-utf8.ndjson";
    require(!det::start(bad_metadata, info), "event start accepted invalid metadata");
    require(!std::filesystem::exists(bad_metadata), "invalid event metadata created output");
    require(!det::enabled() && !det::events_enabled() && !det::complete(),
            "event startup failure retained enabled or complete state");
    const auto unavailable = directory / "missing-directory" / "events.ndjson";
    require(!det::start(unavailable, metadata(true)), "unavailable event output was accepted");
    require(!det::events_enabled(), "failed event output creation enabled producer");
    fixture(directory / "after-event-startup-failure.ndjson", "same");
}

void test_event_queue_overflow(const std::filesystem::path& directory) {
    const auto path = directory / "event-overflow.ndjson";
    require(det::start(path, metadata(true)), "event overflow test start failed");
    det::record(synthetic(0, 0));
    auto event = synthetic_event(SK2_DET_EVENT_cache_hit, 0);
    std::size_t accepted = 0;
    producer_allocations = 0;
    count_allocations = true;
    // Compact copies outrun JSON formatting; keep the saturation input bounded.
    for (unsigned i = 0; i < 32768 && det::events_enabled(); ++i) {
        event.global_tick = i;
        det::record_event(event);
        if (det::events_enabled()) ++accepted;
    }
    count_allocations = false;
    const bool overflowed = !det::enabled();
    det::stop();
    require(producer_allocations == 0, "saturated event producer allocated memory");
    require(overflowed && !det::complete(), "event ring overflow did not fail closed");
    const auto records = lines(load(path));
    require(records.size() == accepted + 3, "overflow did not drain exactly the accepted events");
    for (std::size_t i = 0; i < accepted; ++i) {
        event.global_tick = static_cast<std::uint32_t>(i);
        check_event(records[i + 2], event, i);
    }
    require(records.back() == "{\"type\":\"end\",\"ticks\":1,\"events\":" +
            std::to_string(accepted) +
            ",\"complete\":false,\"reason\":\"recorder event queue full; events were not silently dropped\"}",
            "event overflow footer count or failure reason incorrect");
}

void test_exclusive_and_lifecycle(const std::filesystem::path& directory) {
    const auto path = directory / "existing.ndjson";
    { std::ofstream file(path); file << "do not overwrite\n"; }
    require(!det::start(path, metadata()), "existing recording was overwritten");
    require(load(path) == "do not overwrite\n", "existing output contents changed");
    require(!det::enabled(), "failed start enabled recording");
    det::stop();
    const auto live = directory / "live.ndjson";
    const auto rejected = directory / "rejected.ndjson";
    require(det::start(live, metadata()), "lifecycle start failed");
    require(!det::start(rejected, metadata()), "second start was accepted");
    require(!std::filesystem::exists(rejected), "second start created output");
    require(det::enabled(), "second start disabled original recorder");
    det::record(synthetic());
    det::stop();
    require(det::complete(), "original recording lost after rejected start");

    const auto invalid = directory / "invalid-utf8.ndjson";
    auto info = metadata();
    info.compiler = "\xc0\xaf";
    require(!det::start(invalid, info), "invalid UTF-8 metadata accepted");
    require(!std::filesystem::exists(invalid), "invalid metadata created output");
    require(!det::complete(), "failed start retained old complete status");
}

void test_failures(const std::filesystem::path& directory) {
    fixture(directory / "empty.ndjson", "inactive");
    require(load(directory / "empty.ndjson").find("\"complete\":false") != std::string::npos,
            "empty capture advertised completeness");
    for (unsigned kind = 0; kind < 4; ++kind) {
        const auto path = directory / ("invalid-" + std::to_string(kind) + ".ndjson");
        require(det::start(path, metadata()), "malformed test start failed");
        auto sample = synthetic();
        det::record(sample);
        if (kind == 0) sample.error = 1;
        if (kind == 1) sample.racer_count = SK2_DET_MAX_RACERS + 1;
        if (kind == 2) sample.projectile_count = SK2_DET_MAX_PROJECTILES + 1;
        if (kind == 3) sample.race_active = 2;
        count_allocations = true;
        producer_allocations = 0;
        det::record(sample);
        count_allocations = false;
        require(producer_allocations == 0, "failure path allocated on producer");
        require(!det::enabled(), "invalid sample did not disable producer");
        det::record(synthetic()); // Disabled calls must not add ticks.
        det::stop();
        require(!det::complete(), "invalid sample declared complete");
        const auto records = lines(load(path));
        require(records.size() == 3, "invalid sample or later disabled tick was serialized");
        require(records.back().find("\"ticks\":1,\"complete\":false") != std::string::npos,
                "malformed sample footer incorrect");
    }
}

void test_queue_overflow(const std::filesystem::path& directory, bool events = false) {
    const auto path = directory / (events ? "tick-overflow-v2.ndjson" : "overflow.ndjson");
    require(det::start(path, metadata(events)), "overflow test start failed");
    if (events) det::record_event(synthetic_event(SK2_DET_EVENT_cache_hit, 120));
    const auto sample = synthetic(SK2_DET_MAX_RACERS, SK2_DET_MAX_PROJECTILES);
    producer_allocations = 0;
    count_allocations = true;
    // Maximum-sized producer copies outrun consumer decimal/JSON formatting.
    // Bound the stress input; never run an unbounded saturation benchmark.
    for (unsigned i = 0; i < 4096 && det::enabled(); ++i) det::record(sample);
    count_allocations = false;
    const bool overflowed = !det::enabled();
    det::stop();
    require(producer_allocations == 0, "saturated producer allocated memory");
    require(overflowed, "bounded queue did not saturate under producer burst");
    require(!det::complete(), "queue overflow advertised completeness");
    const auto text = load(path);
    require(text.find("\"complete\":true") == std::string::npos,
            "overflow produced a successful footer");
    require(text.find("queue full") != std::string::npos, "overflow reason missing");
    if (events) {
        require(text.find("\"events\":1,\"complete\":false") != std::string::npos,
                "tick overflow lost drained event count");
    }
}

#ifndef _WIN32
void test_write_error(const std::filesystem::path& directory, bool events = false) {
    const auto path = directory / (events ? "write-error-v2.ndjson" : "write-error.ndjson");
    require(det::start(path, metadata(events)), "write error test start failed");
    struct rlimit original{};
    if (::getrlimit(RLIMIT_FSIZE, &original) != 0) {
        det::stop();
        throw std::runtime_error("getrlimit failed");
    }
    auto limited = original;
    limited.rlim_cur = static_cast<rlim_t>(std::filesystem::file_size(path) + 32);
    const auto old_signal = std::signal(SIGXFSZ, SIG_IGN);
    if (old_signal == SIG_ERR || ::setrlimit(RLIMIT_FSIZE, &limited) != 0) {
        if (old_signal != SIG_ERR) std::signal(SIGXFSZ, old_signal);
        det::stop();
        throw std::runtime_error("cannot install real output size limit");
    }
    if (events) det::record_event(synthetic_event(SK2_DET_EVENT_cache_snapshot, 120));
    det::record(synthetic(SK2_DET_MAX_RACERS, SK2_DET_MAX_PROJECTILES));
    det::stop();
    const bool restored = ::setrlimit(RLIMIT_FSIZE, &original) == 0;
    const bool signal_restored = std::signal(SIGXFSZ, old_signal) != SIG_ERR;
    require(restored && signal_restored, "cannot restore output size limit");
    require(!det::complete(), "real output failure advertised completeness");
    require(!det::enabled(), "writer failure left producer enabled");
    // A failed close/revocation may remove the artifact to fail closed.
    if (std::filesystem::exists(path)) {
        require(load(path).find("\"complete\":true") == std::string::npos,
                "writer failure left a success footer");
    }
}
#endif

void test_input_metadata(const std::filesystem::path& directory) {
    require(!det::set_input_provenance("not json"), "non-object provenance accepted");
    require(!det::set_input_provenance("{\"a\":\n1}"), "multiline provenance accepted");
    require(!det::set_input_provenance("{\"a\":\"\xff\"}"), "invalid UTF-8 provenance accepted");
    require(!det::set_input_result("{\"a\":1"), "unterminated result accepted");
    const auto path = directory / "input.ndjson";
    require(det::set_input_provenance("{\"tape_id\":\"0123456789abcdef\",\"mode\":\"record\"}"),
            "valid provenance rejected");
    require(det::start(path, metadata()), "input metadata start failed");
    det::record(synthetic());
    require(det::set_input_result("{\"complete\":true}"), "valid result rejected");
    det::stop();
    require(det::complete(), "input recording incomplete");
    auto text = lines(load(path));
    require(text.size() == 3, "input recording line count");
    require(text.front().find("\"version\":3") != std::string::npos, "input header not version 3");
    require(text.front().find("\"input\":{\"tape_id\":\"0123456789abcdef\",\"mode\":\"record\"}") !=
            std::string::npos, "input provenance missing from header");
    require(text.back().find("\"input\":{\"complete\":true}") != std::string::npos, "input result missing");

    require(det::set_input_provenance("") && det::set_input_result(""), "clearing input metadata failed");
    const auto plain = directory / "no-input.ndjson";
    require(det::start(plain, metadata()), "plain start failed");
    det::record(synthetic());
    det::stop();
    text = lines(load(plain));
    require(text.front().find("\"version\":1") != std::string::npos &&
            text.front().find("\"input\"") == std::string::npos &&
            text.back().find("\"input\"") == std::string::npos, "plain recording changed");
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 || argc == 4) {
            require(std::string_view(argv[1]) == "--fixture", "expected --fixture PATH [VARIANT]");
            fixture(argv[2], argc == 4 ? std::string_view(argv[3]) : "same");
            return 0;
        }
        require(argc == 1, "usage: determinism-recorder-test [--fixture PATH [VARIANT]]");
        det::stop();
        require(!det::enabled() && !det::complete(), "initial recorder state incorrect");
        require(!det::events_enabled(), "initial event recorder state incorrect");
        det::Sample disabled;
        disabled.error = 1;
        producer_allocations = 0;
        count_allocations = true;
        det::record(disabled);
        det::record_event(det::Event{});
        count_allocations = false;
        require(producer_allocations == 0, "disabled recorder allocated");
        TemporaryDirectory temporary;
        test_normal(temporary.path);
        test_counts(temporary.path);
        test_exclusive_and_lifecycle(temporary.path);
        test_events(temporary.path);
        test_event_failures(temporary.path);
        test_event_session_edges(temporary.path);
        test_event_startup_allocations(temporary.path);
        test_event_queue_overflow(temporary.path);
        test_failures(temporary.path);
        test_queue_overflow(temporary.path);
        test_queue_overflow(temporary.path, true);
#ifndef _WIN32
        test_write_error(temporary.path);
        test_write_error(temporary.path, true);
#endif
        test_input_metadata(temporary.path);
        std::cout << "determinism recorder tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        count_allocations = false;
        allocations_until_failure = never_fail_allocation;
        det::stop();
        std::cerr << "determinism recorder test: " << error.what() << '\n';
        return 1;
    }
}
