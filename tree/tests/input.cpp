#include "sk2_input.hpp"

#include <chrono>
#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

thread_local bool count_allocations = false;
thread_local std::size_t allocations = 0;

void* operator new(std::size_t size) {
    if (count_allocations) ++allocations;
    if (void* pointer = std::malloc(size == 0 ? 1 : size)) return pointer;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

namespace {
namespace in = sk2::input;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

struct TemporaryDirectory {
    std::filesystem::path path;
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned i = 0; i < 100; ++i) {
            path = std::filesystem::temp_directory_path() /
                ("sk2-input-" + std::to_string(stamp) + "-" + std::to_string(i));
            if (std::filesystem::create_directory(path)) return;
        }
        throw std::runtime_error("cannot create temporary directory");
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

std::vector<char> load(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good(), "cannot read tape");
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void save(const std::filesystem::path& path, const std::vector<char>& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    require(file.good(), "cannot write tape");
}

in::Identity identity() {
    in::Identity result;
    result.rom_hash = "fnv1a64:rom";
    result.mods_hash = "fnv1a64:mods";
    result.build_hash = "fnv1a64:build-linux";
    result.build_version = "1.2.3";
    result.initial_save_hash = "fnv1a64:save";
    result.initial_save_size = 0x200;
    return result;
}

in::Frame frame(unsigned i) {
    in::Frame result;
    result.fresh = (i % 3) != 1;
    result.present_mask = static_cast<std::uint8_t>(i & 0xf);
    result.connected_mask = static_cast<std::uint8_t>((i >> 1) & 0xf);
    for (unsigned pad = 0; pad < 4; ++pad) {
        result.pads[pad].buttons = static_cast<std::uint16_t>(0x8001u * (i + pad) + (pad << 12));
        result.pads[pad].x = static_cast<std::int8_t>(-128 + static_cast<int>((i * 7 + pad) % 256));
        result.pads[pad].y = static_cast<std::int8_t>(127 - static_cast<int>((i * 5 + pad) % 256));
        result.pads[pad].error = static_cast<std::uint8_t>(i * 11 + pad);
    }
    return result;
}

bool same(const in::Frame& a, const in::Frame& b) {
    if (a.fresh != b.fresh || a.present_mask != b.present_mask || a.connected_mask != b.connected_mask) return false;
    for (std::size_t i = 0; i < 4; ++i) {
        if (a.pads[i].buttons != b.pads[i].buttons || a.pads[i].x != b.pads[i].x ||
            a.pads[i].y != b.pads[i].y || a.pads[i].error != b.pads[i].error) return false;
    }
    return true;
}

void record(const std::filesystem::path& path, unsigned count, std::uint16_t start = 0,
            const in::Identity& id = identity()) {
    require(in::start_record(path, id, start), "start_record failed");
    for (unsigned i = 0; i < count; ++i) {
        auto value = frame(i);
        require(in::exchange(static_cast<std::uint16_t>(start + i), value) == in::Status::ready,
                "record exchange failed");
    }
    in::stop();
    require(in::result().ok, "recording not ok");
}

bool replay_fails(const std::filesystem::path& path, const in::Identity& id = identity(),
                  bool allow = false, std::uint16_t start = 0) {
    const bool started = in::start_replay(path, id, allow, start);
    if (started) in::stop();
    return !started && !in::error().empty() && !in::active();
}

void test_round_trip(const std::filesystem::path& dir) {
    for (const std::uint16_t start : {std::uint16_t{0}, std::uint16_t{65534}}) {
        const auto path = dir / ("round-" + std::to_string(start));
        record(path, 10, start);
        const auto recorded = in::result();
        require(recorded.mode == in::Mode::record && recorded.frames == 10 && recorded.ticks == 10,
                "record result counts");
        require(!in::active() && !in::replaying(), "inactive after stop");

        require(in::start_replay(path, identity(), false, start), "replay start");
        require(in::active() && in::replaying() && in::mode() == in::Mode::replay, "replay mode");
        const auto provenance = in::provenance_json();
        for (unsigned i = 0; i < 10; ++i) {
            const auto tick = static_cast<std::uint16_t>(start + i);
            require(in::tick_status(tick) == in::Status::ready, "ready before exchange");
            in::Frame value;
            require(in::exchange(tick, value) == in::Status::ready, "replay exchange");
            require(same(value, frame(i)), "frame differs after round trip");
        }
        require(in::tick_status(static_cast<std::uint16_t>(start + 10)) == in::Status::finished, "EOF is finished");
        in::Frame untouched = frame(99);
        require(in::exchange(static_cast<std::uint16_t>(start + 10), untouched) == in::Status::finished,
                "exchange at EOF finishes");
        require(same(untouched, frame(99)), "EOF must not modify the frame");
        in::stop();
        const auto replayed = in::result();
        require(replayed.ok && replayed.ticks == 10 && replayed.frames == 10 &&
                replayed.tape_id == recorded.tape_id && replayed.content_hash == recorded.content_hash,
                "replay result matches recording");
        require(in::result_json().find("\"complete\":true") != std::string::npos, "result json");
        require(provenance.find("\"mode\":\"replay\"") != std::string::npos, "replay provenance");
    }
}

void test_exclusive_and_inactive(const std::filesystem::path& dir) {
    const auto path = dir / "exclusive";
    record(path, 2);
    const auto before = load(path);
    require(!in::start_record(path, identity(), 0) && !in::error().empty(), "existing tape overwritten");
    require(load(path) == before, "existing tape changed");
    in::Frame value;
    require(in::exchange(0, value) == in::Status::error, "inactive exchange must fail");
    require(!in::active(), "inactive stays inactive");
}

void test_corruption(const std::filesystem::path& dir) {
    const auto good = dir / "good";
    record(good, 3);
    const auto bytes = load(good);
    const auto bad = dir / "bad";
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        save(bad, {bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(length)});
        require(replay_fails(bad), "truncated tape accepted at " + std::to_string(length));
    }
    for (std::size_t offset = 0; offset < bytes.size(); ++offset) {
        auto changed = bytes;
        changed[offset] = static_cast<char>(changed[offset] ^ 0x5a);
        save(bad, changed);
        require(replay_fails(bad), "corrupt tape accepted at " + std::to_string(offset));
    }
    auto trailing = bytes;
    trailing.push_back(0);
    save(bad, trailing);
    require(replay_fails(bad), "trailing byte accepted");
    save(bad, {});
    require(replay_fails(bad), "empty file accepted");
    require(replay_fails(dir / "missing"), "missing file accepted");

    // A recording with no ticks has no valid footer.
    const auto empty = dir / "empty";
    require(in::start_record(empty, identity(), 0), "empty start");
    in::stop();
    require(!in::result().ok, "empty recording must be incomplete");
    require(replay_fails(empty), "zero-tick tape accepted");

    // The unmodified tape remains accepted after all failures.
    require(in::start_replay(good, identity(), false, 0), "good tape rejected");
    in::stop();
    require(!in::result().ok, "unconsumed replay must not be complete");
}

void test_identity(const std::filesystem::path& dir) {
    const auto path = dir / "identity";
    record(path, 2);
    auto id = identity();
    id.rom_hash = "other";
    require(replay_fails(path, id), "ROM mismatch accepted");
    id = identity();
    id.mods_hash = "other";
    require(replay_fails(path, id), "mods mismatch accepted");
    id = identity();
    id.initial_save_hash = "other";
    require(replay_fails(path, id), "save hash mismatch accepted");
    id = identity();
    id.initial_save_size = 0x201;
    require(replay_fails(path, id), "save size mismatch accepted");
    require(replay_fails(path, identity(), false, 1), "start tick mismatch accepted");
    id = identity();
    id.build_version = "9";
    require(replay_fails(path, id), "build version mismatch accepted");
    id = identity();
    id.build_hash = "fnv1a64:build-windows";
    require(replay_fails(path, id), "build hash mismatch accepted without override");
    require(replay_fails(path, id, true, 1), "override must not permit start tick mismatch");
    id.rom_hash = "other";
    require(replay_fails(path, id, true), "override must not permit ROM mismatch");

    id = identity();
    id.build_hash = "fnv1a64:build-windows";
    id.build_version = "9";
    require(in::start_replay(path, id, true, 0), "explicit build override rejected");
    const auto text = in::provenance_json();
    require(text.find("fnv1a64:build-windows") != std::string::npos &&
            text.find("fnv1a64:build-linux") != std::string::npos, "provenance shows both builds");
    in::stop();

    id = identity();
    id.rom_hash = "bad\n";
    require(!in::start_record(dir / "ascii", id, 0), "non-printable identity accepted");
    require(!std::filesystem::exists(dir / "ascii"), "file created for invalid identity");
}

void test_sequence_and_errors(const std::filesystem::path& dir) {
    const auto path = dir / "sequence";
    record(path, 4, 7);
    require(in::start_replay(path, identity(), false, 7), "start");
    in::Frame value;
    require(in::exchange(7, value) == in::Status::ready, "first");
    require(in::tick_status(9) == in::Status::error, "skipped tick must be an error");
    require(in::exchange(8, value) == in::Status::error, "mismatch is sticky");
    require(!in::error().empty(), "mismatch error text");
    in::stop();
    require(!in::result().ok, "partial/mismatched replay must be incomplete");
    require(in::result_json().find("\"complete\":false") != std::string::npos, "partial result json");

    const auto recorded = dir / "rec-sequence";
    require(in::start_record(recorded, identity(), 5), "record start");
    in::Frame first = frame(0);
    require(in::exchange(5, first) == in::Status::ready, "first record");
    require(in::exchange(7, first) == in::Status::error, "recorder skipped a tick");
    in::stop();
    require(!in::result().ok, "failed recording must be incomplete");
    require(replay_fails(recorded, identity(), false, 5), "failed recording replayable");

    const auto malformed = dir / "malformed";
    require(in::start_record(malformed, identity(), 0), "start malformed");
    in::Frame bad = frame(0);
    bad.present_mask = 0x10;
    require(in::exchange(0, bad) == in::Status::error, "mask above four pads accepted");
    in::stop();
    require(!in::result().ok, "malformed recording must be incomplete");
}

void test_allocation_free_and_volume(const std::filesystem::path& dir) {
    const auto path = dir / "volume";
    require(in::start_record(path, identity(), 0), "volume start");
    constexpr unsigned count = 30000;
    unsigned accepted = 0;
    bool failed = false;
    in::Frame value = frame(1);
    count_allocations = true;
    allocations = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (in::exchange(static_cast<std::uint16_t>(i), value) != in::Status::ready) {
            failed = true;
            break;
        }
        ++accepted;
    }
    const auto producer_allocations = allocations;
    count_allocations = false;
    require(producer_allocations == 0, "exchange allocated");
    in::stop();
    if (failed) {
        require(!in::result().ok && replay_fails(path), "overflowed recording not fail-closed");
    } else {
        require(in::result().ok && in::result().ticks == accepted, "volume result");
        require(in::start_replay(path, identity(), false, 0), "volume replay");
        for (unsigned i = 0; i < count; ++i) {
            require(in::exchange(static_cast<std::uint16_t>(i), value) == in::Status::ready, "volume exchange");
        }
        require(in::tick_status(static_cast<std::uint16_t>(count)) == in::Status::finished, "volume EOF");
        in::stop();
        require(in::result().ok, "volume replay result");
    }
}

void test_rejected_second_start(const std::filesystem::path& dir) {
    for (const bool replay : {false, true}) {
        const auto path = dir / (replay ? "second-replay" : "second-record");
        const auto other = dir / "second-other";
        if (replay) record(path, 3);
        in::Frame value = frame(0);
        if (replay) {
            require(in::start_replay(path, identity(), false, 0), "replay start");
            require(in::exchange(0, value) == in::Status::ready, "first replayed frame");
        } else {
            require(in::start_record(path, identity(), 0), "record start");
            require(in::exchange(0, value) == in::Status::ready, "first recorded frame");
        }
        require(!in::start_record(other, identity(), 0), "second start accepted");
        require(!in::start_replay(path, identity(), false, 0), "second replay start accepted");
        require(!in::error().empty(), "rejected start has no observable error");
        require(!std::filesystem::exists(other), "rejected start created a file");
        require(in::active() && in::mode() == (replay ? in::Mode::replay : in::Mode::record),
                "rejected start disturbed the session");
        for (unsigned i = 1; i < 3; ++i) {
            value = frame(i);
            require(in::exchange(static_cast<std::uint16_t>(i), value) == in::Status::ready,
                    "session stopped working after a rejected start");
            if (replay) require(same(value, frame(i)), "replayed frame changed");
        }
        in::stop();
        const auto result = in::result();
        require(result.ok && result.error.empty() && result.ticks == 3, "final result polluted by rejected start");
        require(in::result_json().find("\"error\":\"\"") != std::string::npos, "result json error not empty");
    }
}

void test_size_cap_and_footer_failure(const std::filesystem::path& dir) {
    const auto big = dir / "big";
    { std::ofstream create(big, std::ios::binary); }
    std::filesystem::resize_file(big, (std::uintmax_t{64} << 20) + 1);
    require(replay_fails(big), "tape above the 64 MiB limit accepted");
#ifndef _WIN32
    const auto reference = dir / "reference";
    record(reference, 3);
    const auto total = std::filesystem::file_size(reference);
    const auto path = dir / "limited";
    rlimit original;
    require(getrlimit(RLIMIT_FSIZE, &original) == 0, "getrlimit failed");
    rlimit limited = original;
    limited.rlim_cur = static_cast<rlim_t>(total - 1);  // records fit; the footer does not
    const auto old_signal = std::signal(SIGXFSZ, SIG_IGN);
    require(old_signal != SIG_ERR && setrlimit(RLIMIT_FSIZE, &limited) == 0, "cannot limit output size");
    bool ok = in::start_record(path, identity(), 0);
    for (unsigned i = 0; ok && i < 3; ++i) {
        auto value = frame(i);
        ok = in::exchange(static_cast<std::uint16_t>(i), value) == in::Status::ready;
    }
    in::stop();
    const bool restored = setrlimit(RLIMIT_FSIZE, &original) == 0;
    std::signal(SIGXFSZ, old_signal);
    require(restored, "cannot restore output size limit");
    require(!in::result().ok, "footer write failure advertised success");
    if (std::filesystem::exists(path)) require(replay_fails(path), "failed footer left a valid tape");
#endif
}

} // namespace

int main() {
    try {
        TemporaryDirectory directory;
        test_round_trip(directory.path);
        test_exclusive_and_inactive(directory.path);
        test_corruption(directory.path);
        test_identity(directory.path);
        test_sequence_and_errors(directory.path);
        test_allocation_free_and_volume(directory.path);
        test_size_cap_and_footer_failure(directory.path);
        test_rejected_second_start(directory.path);
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "input tape tests passed\n";
    return 0;
}
