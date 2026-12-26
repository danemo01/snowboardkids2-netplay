#include "sk2_input.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace sk2::input {
namespace {

// Header: magic, version, tape_id, start_tick, initial_save_size, then five
// length-prefixed (u8) strings. Records: 23 bytes each. Footer: magic, ticks,
// content_hash. All integers are little-endian.
constexpr char header_magic[8] = {'S', 'K', '2', 'I', 'N', 'P', 'U', 'T'};
constexpr char footer_magic[8] = {'S', 'K', '2', 'I', 'N', 'E', 'N', 'D'};
constexpr std::uint32_t format_version = 1;
constexpr std::size_t record_size = 3 + 4 * 5;
constexpr std::size_t footer_size = 8 + 8 + 8;
constexpr std::size_t queue_capacity = 4096;
constexpr std::uint64_t max_tape_bytes = UINT64_C(64) << 20;
constexpr std::uint64_t fnv_basis = UINT64_C(14695981039346656037);
constexpr std::uint64_t fnv_prime = UINT64_C(1099511628211);

enum class Failure : unsigned char {
    none, malformed_frame, tick_sequence, queue_full, writer, empty, inactive,
    tape_ended, tick_mismatch, tape_full, start, session_missing
};

const char* failure_text(Failure failure) noexcept {
    switch (failure) {
    case Failure::none: return "";
    case Failure::malformed_frame: return "malformed controller frame";
    case Failure::tick_sequence: return "recorded tick does not continue the exact sequence";
    case Failure::queue_full: return "input recorder queue full; ticks were not silently dropped";
    case Failure::writer: return "input tape write, flush or close failed";
    case Failure::empty: return "no input ticks recorded";
    case Failure::inactive: return "input exchange while input recording/replay is inactive";
    case Failure::tape_ended: return "replay stopped before the tape was exhausted";
    case Failure::tick_mismatch: return "replay tick does not match the tape sequence";
    case Failure::tape_full: return "input tape size limit reached";
    case Failure::session_missing: return "rollback session history has no frame for the requested tick";
    case Failure::start: return "";
    }
    return "unknown input error";
}

// Speculative override table (Gate H, see sk2_input.hpp). Declared before `state` so it outlives State's destructor.
constexpr std::size_t max_overrides = 16;
struct OverrideTable {
    std::mutex lock;
    std::array<Override, max_overrides> ranges{};
    std::size_t count = 0;
    std::atomic<bool> any{false};          // hot-path guard: no lock is taken while the table is empty
    std::atomic<std::uint64_t> applied{0}; // frames served from an override (diagnostic; never rewound)
} overrides;

struct Slot {
    std::array<std::uint8_t, record_size> bytes;
};

struct State {
    std::atomic<Mode> mode{Mode::off};
    std::atomic<Failure> failure{Failure::none};
    std::string start_error;
    std::string rejected;
    Identity identity;
    std::uint16_t start_tick = 0;
    std::uint64_t tape_id = 0;

    // Record.
    std::unique_ptr<Slot[]> queue;
    alignas(64) std::atomic<std::size_t> head{0};
    alignas(64) std::atomic<std::size_t> tail{0};
    std::atomic<bool> stopping{false};
    std::thread writer;
    std::FILE* file = nullptr;
    std::filesystem::path path;
    std::uint64_t hash = fnv_basis;
    std::atomic<std::uint64_t> written{0};
    std::uint64_t produced = 0;
    std::size_t header_size = 0;

    // Replay.
    std::vector<std::uint8_t> tape;
    std::size_t records_offset = 0;
    std::uint64_t count = 0;
    std::uint64_t index = 0;
    FrameServer* server = nullptr; // Session: where the exchange gets its frames.

    bool stopped = true;
    Result final_result;
    std::string tape_build_hash, tape_build_version;

    ~State() { stop(); }
};

State state;

void fail(Failure failure) noexcept {
    auto expected = Failure::none;
    state.failure.compare_exchange_strong(expected, failure, std::memory_order_relaxed);
}

void put_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
}
void put_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}
void put_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

std::uint64_t get_u64(const std::uint8_t* p) noexcept {
    std::uint64_t value = 0;
    for (int i = 7; i >= 0; --i) value = (value << 8) | p[i];
    return value;
}

void hash_bytes(std::uint64_t& hash, const std::uint8_t* bytes, std::size_t size) noexcept {
    for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * fnv_prime;
}

bool printable(std::string_view text) noexcept {
    if (text.size() > 255) return false;
    for (const char c : text) {
        if (c < 0x20 || c > 0x7e) return false;
    }
    return true;
}

bool valid_identity(const Identity& identity) noexcept {
    return printable(identity.rom_hash) && printable(identity.mods_hash) &&
           printable(identity.build_hash) && printable(identity.build_version) &&
           printable(identity.initial_save_hash);
}

std::vector<std::uint8_t> make_header(const Identity& identity, std::uint64_t tape_id,
                                      std::uint16_t start_tick) {
    std::vector<std::uint8_t> out(header_magic, header_magic + sizeof(header_magic));
    put_u32(out, format_version);
    put_u64(out, tape_id);
    put_u16(out, start_tick);
    put_u32(out, identity.initial_save_size);
    for (const std::string* text : {&identity.rom_hash, &identity.mods_hash, &identity.build_hash,
                                    &identity.build_version, &identity.initial_save_hash}) {
        out.push_back(static_cast<std::uint8_t>(text->size()));
        out.insert(out.end(), text->begin(), text->end());
    }
    return out;
}

bool valid_frame(const Frame& frame) noexcept {
    return frame.present_mask <= 0xf && frame.connected_mask <= 0xf;
}

void encode(const Frame& frame, std::uint8_t* out) noexcept {
    out[0] = frame.fresh ? 1 : 0;
    out[1] = frame.present_mask;
    out[2] = frame.connected_mask;
    out += 3;
    for (const auto& pad : frame.pads) {
        out[0] = static_cast<std::uint8_t>(pad.buttons);
        out[1] = static_cast<std::uint8_t>(pad.buttons >> 8);
        out[2] = static_cast<std::uint8_t>(pad.x);
        out[3] = static_cast<std::uint8_t>(pad.y);
        out[4] = pad.error;
        out += 5;
    }
}

// Returns false for a record which is not canonical.
bool decode(const std::uint8_t* in, Frame& frame) noexcept {
    if (in[0] > 1 || in[1] > 0xf || in[2] > 0xf) return false;
    frame.fresh = in[0] != 0;
    frame.present_mask = in[1];
    frame.connected_mask = in[2];
    in += 3;
    for (auto& pad : frame.pads) {
        pad.buttons = static_cast<std::uint16_t>(in[0] | (in[1] << 8));
        pad.x = static_cast<std::int8_t>(in[2]);
        pad.y = static_cast<std::int8_t>(in[3]);
        pad.error = in[4];
        in += 5;
    }
    return true;
}

std::FILE* open_exclusive(const std::filesystem::path& path) noexcept {
#ifdef _WIN32
    const int fd = _wopen(path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                          _S_IREAD | _S_IWRITE);
    if (fd < 0) return nullptr;
    std::FILE* file = _fdopen(fd, "wb");
    if (!file) _close(fd);
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) return nullptr;
    std::FILE* file = ::fdopen(fd, "wb");
    if (!file) ::close(fd);
#endif
    return file;
}

void writer_main() noexcept {
    bool output_failed = false;
    std::uint64_t written = 0;
    for (;;) {
        const auto tail = state.tail.load(std::memory_order_relaxed);
        const auto head = state.head.load(std::memory_order_acquire);
        if (tail != head) {
            const auto& slot = state.queue[tail % queue_capacity];
            if (!output_failed) {
                if (std::fwrite(slot.bytes.data(), 1, record_size, state.file) != record_size) {
                    fail(Failure::writer);
                    output_failed = true;
                } else {
                    hash_bytes(state.hash, slot.bytes.data(), record_size);
                    state.written.store(++written, std::memory_order_relaxed);
                }
            }
            state.tail.store(tail + 1, std::memory_order_release);
        } else if (state.stopping.load(std::memory_order_acquire)) {
            if (tail == state.head.load(std::memory_order_acquire)) break;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

std::uint64_t file_position(std::FILE* file) noexcept {
#ifdef _WIN32
    const auto offset = _ftelli64(file);
#else
    const auto offset = ::ftello(file);
#endif
    return offset < 0 ? UINT64_MAX : static_cast<std::uint64_t>(offset);
}

// A second reference to the same file lets a footer be revoked even after
// fclose has failed.
int duplicate_file(std::FILE* file) noexcept {
#ifdef _WIN32
    return _dup(_fileno(file));
#else
    return ::dup(::fileno(file));
#endif
}

bool close_descriptor(int descriptor) noexcept {
#ifdef _WIN32
    return _close(descriptor) == 0;
#else
    return ::close(descriptor) == 0;
#endif
}

bool revoke_footer(int descriptor, std::uint64_t length) noexcept {
#ifdef _WIN32
    return _chsize_s(descriptor, static_cast<__int64>(length)) == 0;
#else
    if (length > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) return false;
    return ::ftruncate(descriptor, static_cast<off_t>(length)) == 0;
#endif
}

// A failed or empty recording gets no valid footer. If flushing or closing
// fails after the footer was written, the footer is truncated through a
// duplicate descriptor and the file is removed; failures to do either are
// reported, never ignored.
void finish_record() noexcept {
    const auto ticks = state.written.load(std::memory_order_relaxed);
    if (ticks == 0) fail(Failure::empty);
    if (std::fflush(state.file) != 0) fail(Failure::writer);
    const auto footer_offset = file_position(state.file);
    if (footer_offset == UINT64_MAX) fail(Failure::writer);
    const int recovery = duplicate_file(state.file);
    if (recovery < 0) fail(Failure::writer);
    bool footer_written = false;
    if (state.failure.load(std::memory_order_relaxed) == Failure::none) {
        try {
            std::vector<std::uint8_t> footer(footer_magic, footer_magic + sizeof(footer_magic));
            put_u64(footer, ticks);
            put_u64(footer, state.hash);
            footer_written = true;
            if (std::fwrite(footer.data(), 1, footer.size(), state.file) != footer.size()) {
                fail(Failure::writer);
            }
        } catch (...) {
            fail(Failure::writer);
        }
    }
    if (std::fflush(state.file) != 0 || std::ferror(state.file)) fail(Failure::writer);
    if (std::fclose(state.file) != 0) fail(Failure::writer);
    state.file = nullptr;
    if (footer_written && recovery >= 0 &&
        state.failure.load(std::memory_order_relaxed) != Failure::none &&
        !revoke_footer(recovery, footer_offset)) {
        std::fputs("SK2 input: could not revoke failed tape footer\n", stderr);
    }
    if (recovery >= 0 && !close_descriptor(recovery)) fail(Failure::writer);
    if (state.failure.load(std::memory_order_relaxed) == Failure::writer) {
        std::error_code removal;
        std::filesystem::remove(state.path, removal);
        if (removal) std::fputs("SK2 input: could not remove invalid input tape\n", stderr);
    }
}

// Release everything and describe the failure; always returns false.
bool start_failed(std::string message) {
    state.start_error = std::move(message);
    state.failure.store(Failure::start, std::memory_order_relaxed);
    state.mode.store(Mode::off, std::memory_order_release);
    state.queue.reset();
    state.tape.clear();
    state.tape.shrink_to_fit();
    state.stopped = true;
    return false;
}

bool begin(const Identity& identity) {
    if (state.mode.load(std::memory_order_relaxed) != Mode::off || !state.stopped) {
        state.rejected = "input already started; call stop first";
        return false;
    }
    state.failure.store(Failure::none, std::memory_order_relaxed);
    state.start_error.clear();
    state.rejected.clear();
    state.final_result = Result{};
    state.stopping.store(false, std::memory_order_relaxed);
    state.head.store(0, std::memory_order_relaxed);
    state.tail.store(0, std::memory_order_relaxed);
    state.written.store(0, std::memory_order_relaxed);
    state.hash = fnv_basis;
    state.produced = state.count = state.index = 0;
    state.server = nullptr;
    state.tape_id = 0;
    if (!valid_identity(identity)) {
        return start_failed("identity strings must be printable ASCII of at most 255 bytes");
    }
    state.identity = identity;
    state.tape_build_hash = identity.build_hash;
    state.tape_build_version = identity.build_version;
    return true;
}

struct Reader {
    const std::uint8_t* data;
    std::size_t size;
    std::size_t offset = 0;
    bool take(std::size_t count, const std::uint8_t*& out) noexcept {
        if (size - offset < count) return false;
        out = data + offset;
        offset += count;
        return true;
    }
    bool u32(std::uint32_t& value) noexcept {
        const std::uint8_t* p;
        if (!take(4, p)) return false;
        value = p[0] | (p[1] << 8) | (static_cast<std::uint32_t>(p[2]) << 16) |
                (static_cast<std::uint32_t>(p[3]) << 24);
        return true;
    }
    bool u64(std::uint64_t& value) noexcept {
        const std::uint8_t* p;
        if (!take(8, p)) return false;
        value = get_u64(p);
        return true;
    }
    bool text(std::string& value) {
        const std::uint8_t* p;
        if (!take(1, p)) return false;
        const std::uint8_t* chars;
        if (!take(*p, chars)) return false;
        value.assign(reinterpret_cast<const char*>(chars), *p);
        return printable(value);
    }
};

const char* hex(std::uint64_t value, char (&text)[17]) noexcept {
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
    return text;
}

void json_string(std::string& out, std::string_view text) {
    out += '"';
    for (const char c : text) {
        const bool ok = c >= 0x20 && c <= 0x7e;
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else out += ok ? c : '?';
    }
    out += '"';
}

// The mode written to the determinism log's `input` object (README: `record` or `replay`; compare-determinism.py accepts nothing else).
// A rollback session writes its committed tape through the recorder's writer, so its log says `record`.
const char* mode_name(Mode mode) noexcept {
    return mode == Mode::record || mode == Mode::session ? "record" : mode == Mode::replay ? "replay" : "off";
}

} // namespace

// Record and session share the writer: header, exclusive file, 4096-slot queue, writer thread. A session additionally
// installs its frame server before the mode becomes visible.
bool start_writer(const std::filesystem::path& path, const Identity& identity, std::uint16_t start_tick, Mode mode,
                  FrameServer* server) {
    if (!begin(identity)) return false;
    try {
        std::random_device random;
        do {
            state.tape_id = (static_cast<std::uint64_t>(random()) << 32) ^ random();
        } while (state.tape_id == 0);
        state.start_tick = start_tick;
        const auto header = make_header(identity, state.tape_id, start_tick);
        state.header_size = header.size();
        state.queue = std::make_unique<Slot[]>(queue_capacity);
        state.path = path;
        state.file = open_exclusive(path);
        if (!state.file) return start_failed("exclusive input tape creation failed: " + path.string());
        hash_bytes(state.hash, header.data(), header.size());
        if (std::fwrite(header.data(), 1, header.size(), state.file) != header.size() ||
            std::fflush(state.file) != 0) {
            std::fclose(state.file);
            state.file = nullptr;
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
            return start_failed("could not write input tape header");
        }
        state.stopped = false;
        state.server = server;
        state.mode.store(mode, std::memory_order_release);
        state.writer = std::thread(writer_main);
        return true;
    } catch (const std::exception& error) {
        if (state.file) { std::fclose(state.file); state.file = nullptr; }
        return start_failed(std::string("input recording startup failed: ") + error.what());
    }
}

bool start_record(const std::filesystem::path& path, const Identity& identity,
                  std::uint16_t start_tick) {
    return start_writer(path, identity, start_tick, Mode::record, nullptr);
}

bool start_session(const std::filesystem::path& committed_tape, const Identity& identity, std::uint16_t start_tick,
                   FrameServer* server) {
    if (server == nullptr) {
        state.rejected = "a rollback session needs a frame server";
        return false;
    }
    return start_writer(committed_tape, identity, start_tick, Mode::session, server);
}

namespace {
struct ParsedTape {
    std::vector<std::uint8_t> bytes;
    std::size_t records_offset = 0;
    std::uint64_t count = 0, tape_id = 0, hash = 0;
    std::uint16_t start_tick = 0;
    std::string build_hash, build_version;
};

// Reads and validates `path` against `identity`; touches no session state. On failure returns false with the text in `error`.
bool parse_tape(const std::filesystem::path& path, const Identity& identity, bool allow_build_difference,
                std::uint16_t start_tick, ParsedTape& out, std::string& error) {
    try {
        std::error_code code;
        const auto size = std::filesystem::file_size(path, code);
        if (code) { error = "cannot stat input tape: " + path.string(); return false; }
        if (size > max_tape_bytes) { error = "input tape is too large"; return false; }
        if (size < sizeof(header_magic) + footer_size) { error = "input tape is truncated"; return false; }
        std::ifstream stream(path, std::ios::binary);
        out.bytes.resize(static_cast<std::size_t>(size));
        if (!stream.read(reinterpret_cast<char*>(out.bytes.data()),
                         static_cast<std::streamsize>(size)) ||
            stream.peek() != std::ifstream::traits_type::eof()) {
            error = "cannot read input tape completely (or it changed while reading)";
            return false;
        }

        Reader reader{out.bytes.data(), out.bytes.size()};
        const std::uint8_t* magic;
        std::uint32_t version = 0, save_size = 0;
        std::uint64_t tape_id = 0;
        const std::uint8_t* tick_bytes;
        Identity tape;
        if (!reader.take(sizeof(header_magic), magic) || std::memcmp(magic, header_magic, 8) != 0) {
            error = "not an SK2 input tape (bad magic)";
            return false;
        }
        if (!reader.u32(version) || version != format_version) {
            error = "unsupported input tape version";
            return false;
        }
        if (!reader.u64(tape_id) || !reader.take(2, tick_bytes) || !reader.u32(save_size) ||
            !reader.text(tape.rom_hash) || !reader.text(tape.mods_hash) ||
            !reader.text(tape.build_hash) || !reader.text(tape.build_version) ||
            !reader.text(tape.initial_save_hash)) {
            error = "input tape header is truncated or invalid";
            return false;
        }
        tape.initial_save_size = save_size;
        const auto tape_start = static_cast<std::uint16_t>(tick_bytes[0] | (tick_bytes[1] << 8));
        if (tape_id == 0) { error = "input tape has no tape id"; return false; }

        const std::size_t records_offset = reader.offset;
        const std::size_t body = out.bytes.size() - records_offset;
        if (body < footer_size || (body - footer_size) % record_size != 0) {
            error = "input tape size does not match whole records and footer";
            return false;
        }
        const std::uint64_t count = (body - footer_size) / record_size;
        const std::uint8_t* footer = out.bytes.data() + records_offset + count * record_size;
        if (std::memcmp(footer, footer_magic, 8) != 0) { error = "input tape has no complete footer"; return false; }
        if (count == 0) { error = "input tape contains zero ticks"; return false; }
        if (get_u64(footer + 8) != count) { error = "input tape footer tick count mismatch"; return false; }
        std::uint64_t hash = fnv_basis;
        hash_bytes(hash, out.bytes.data(), records_offset + count * record_size);
        if (get_u64(footer + 16) != hash) { error = "input tape integrity hash mismatch"; return false; }
        Frame scratch;
        for (std::uint64_t i = 0; i < count; ++i) {
            if (!decode(out.bytes.data() + records_offset + i * record_size, scratch)) {
                error = "input tape contains a malformed record";
                return false;
            }
        }

        if (tape_start != start_tick) { error = "input tape start tick differs from the live start tick"; return false; }
        auto mismatch = [&](const char* name) {
            error = std::string("input tape ") + name + " differs from the live run";
            return false;
        };
        if (tape.rom_hash != identity.rom_hash) return mismatch("ROM identity");
        if (tape.mods_hash != identity.mods_hash) return mismatch("mod identity");
        if (tape.initial_save_hash != identity.initial_save_hash ||
            tape.initial_save_size != identity.initial_save_size) {
            return mismatch("initial save identity");
        }
        if (!allow_build_difference && (tape.build_version != identity.build_version ||
                                        tape.build_hash != identity.build_hash)) {
            return mismatch("build identity (hash/version)");
        }
        out.records_offset = records_offset;
        out.count = count;
        out.tape_id = tape_id;
        out.hash = hash;
        out.start_tick = tape_start;
        out.build_hash = tape.build_hash;
        out.build_version = tape.build_version;
        return true;
    } catch (const std::exception& exception) {
        error = std::string("input replay startup failed: ") + exception.what();
        return false;
    }
}
} // namespace

bool start_replay(const std::filesystem::path& path, const Identity& identity,
                  bool allow_build_difference, std::uint16_t start_tick) {
    if (!begin(identity)) return false;
    ParsedTape tape;
    std::string error;
    if (!parse_tape(path, identity, allow_build_difference, start_tick, tape, error)) return start_failed(error);
    state.tape = std::move(tape.bytes);
    state.tape_id = tape.tape_id;
    state.start_tick = tape.start_tick;
    state.records_offset = tape.records_offset;
    state.count = tape.count;
    state.hash = tape.hash;
    state.tape_build_hash = tape.build_hash;
    state.tape_build_version = tape.build_version;
    state.stopped = false;
    override_clear();
    state.mode.store(Mode::replay, std::memory_order_release);
    return true;
}

bool load_tape(const std::filesystem::path& path, const Identity& identity, bool allow_build_difference,
               std::uint16_t start_tick, std::vector<Frame>& frames, std::string& error) {
    frames.clear();
    if (!valid_identity(identity)) {
        error = "identity strings must be printable ASCII of at most 255 bytes";
        return false;
    }
    ParsedTape tape;
    if (!parse_tape(path, identity, allow_build_difference, start_tick, tape, error)) return false;
    frames.resize(static_cast<std::size_t>(tape.count));
    for (std::uint64_t i = 0; i < tape.count; ++i)
        decode(tape.bytes.data() + tape.records_offset + i * record_size, frames[static_cast<std::size_t>(i)]);
    return true;
}
bool active() noexcept { return state.mode.load(std::memory_order_acquire) != Mode::off; }
bool replaying() noexcept { return state.mode.load(std::memory_order_acquire) == Mode::replay; }
Mode mode() noexcept { return state.mode.load(std::memory_order_acquire); }
bool serving() noexcept {
    const auto current = state.mode.load(std::memory_order_acquire);
    return current == Mode::replay || current == Mode::session;
}

std::uint64_t replay_cursor() noexcept { return state.index; }
std::uint64_t replay_count() noexcept { return state.count; }
bool replay_seek(std::uint64_t index) noexcept {
    const auto current = state.mode.load(std::memory_order_acquire);
    if ((current != Mode::replay && current != Mode::session) ||
        state.failure.load(std::memory_order_relaxed) != Failure::none) return false;
    // Replay: any consumed position of the in-memory tape (its content hash was fixed at load: only the cursor moves).
    // Session: backward only (a restore); the history ahead of the cursor belongs to the session.
    if (index > (current == Mode::replay ? state.count : state.index)) return false;
    state.index = index;
    return true;
}

// ---- speculative input override (Gate H) ----------------------------------------------------------------------------
// Control thread, only while the run is paused (every guest parked); the exchange reads the table on the main guest.
OverrideResult override_set(const Override& request) noexcept {
    if (state.mode.load(std::memory_order_acquire) != Mode::replay ||
        state.failure.load(std::memory_order_relaxed) != Failure::none) return OverrideResult::not_replay;
    bool any_pad = false;
    for (const auto& pad : request.pads) any_pad = any_pad || pad.set;
    if (request.count == 0 || !any_pad) return OverrideResult::invalid;
    if (request.first < state.index) return OverrideResult::past;
    if (request.first >= state.count || request.count > state.count - request.first) return OverrideResult::beyond_tape;
    std::lock_guard lock(overrides.lock);
    for (std::size_t i = 0; i < overrides.count; ++i) {
        const auto& other = overrides.ranges[i];
        if (request.first < other.first + other.count && other.first < request.first + request.count)
            return OverrideResult::overlap;
    }
    if (overrides.count == overrides.ranges.size()) return OverrideResult::full;
    overrides.ranges[overrides.count++] = request;
    overrides.any.store(true, std::memory_order_release);
    return OverrideResult::ok;
}
void override_clear() noexcept {
    std::lock_guard lock(overrides.lock);
    overrides.count = 0;
    overrides.any.store(false, std::memory_order_release);
}
std::vector<Override> override_list() {
    std::lock_guard lock(overrides.lock);
    return std::vector<Override>(overrides.ranges.begin(), overrides.ranges.begin() + overrides.count);
}
std::uint64_t override_applied() noexcept { return overrides.applied.load(std::memory_order_relaxed); }
bool override_consumed(std::uint64_t& first) noexcept {
    std::lock_guard lock(overrides.lock);
    bool found = false;
    for (std::size_t i = 0; i < overrides.count; ++i) {
        if (overrides.ranges[i].first >= state.index || (found && overrides.ranges[i].first >= first)) continue;
        first = overrides.ranges[i].first;
        found = true;
    }
    return found;
}
std::string override_checkpoint_refusal() {
    std::uint64_t first = 0;
    if (!override_consumed(first)) return {};
    return "an input override has already been applied from frame " + std::to_string(first) + " (cursor " +
           std::to_string(state.index) + "): clear it (input_clear) before a checkpoint";
}
namespace {
// Replaces the listed pads' buttons/stick of the decoded tape record `index`. fresh, masks and errno stay the tape's.
void apply_override(std::uint64_t index, Frame& frame) noexcept {
    std::lock_guard lock(overrides.lock);
    for (std::size_t i = 0; i < overrides.count; ++i) {
        const auto& range = overrides.ranges[i];
        if (index < range.first || index - range.first >= range.count) continue;
        for (std::size_t pad = 0; pad < frame.pads.size(); ++pad) {
            if (!range.pads[pad].set) continue;
            frame.pads[pad].buttons = range.pads[pad].buttons;
            frame.pads[pad].x = range.pads[pad].x;
            frame.pads[pad].y = range.pads[pad].y;
        }
        overrides.applied.fetch_add(1, std::memory_order_relaxed);
        return;
    }
}
} // namespace

Status tick_status(std::uint16_t tick) noexcept {
    if (state.failure.load(std::memory_order_relaxed) != Failure::none) return Status::error;
    const auto current = state.mode.load(std::memory_order_acquire);
    if (current == Mode::session) {
        // Non-consuming and evaluated before the admission wait of the frame it announces, so its history entry may not
        // exist yet; and the end of a bounded source is NOT the end of the run here: the session still has to confirm and
        // possibly correct the tail while the guest stays parked at admission. The session hook ends the run (finish_after_drain).
        if (tick != static_cast<std::uint16_t>(state.start_tick + state.index)) {
            fail(Failure::tick_mismatch);
            return Status::error;
        }
        return Status::ready;
    }
    if (current != Mode::replay) return Status::ready;
    if (state.index == state.count) return Status::finished;
    if (tick != static_cast<std::uint16_t>(state.start_tick + state.index)) {
        fail(Failure::tick_mismatch);
        return Status::error;
    }
    return Status::ready;
}

bool session_commit(const Frame& frame) noexcept {
    if (state.mode.load(std::memory_order_acquire) != Mode::session ||
        state.failure.load(std::memory_order_relaxed) != Failure::none) return false;
    if (!valid_frame(frame)) {
        fail(Failure::malformed_frame);
        return false;
    }
    if (state.header_size + (state.produced + 1) * record_size + footer_size > max_tape_bytes) {
        fail(Failure::tape_full);
        return false;
    }
    const auto head = state.head.load(std::memory_order_relaxed);
    if (head - state.tail.load(std::memory_order_acquire) == queue_capacity) {
        fail(Failure::queue_full);
        return false;
    }
    encode(frame, state.queue[head % queue_capacity].bytes.data());
    state.head.store(head + 1, std::memory_order_release);
    ++state.produced;
    return true;
}
std::uint64_t session_committed() noexcept { return state.produced; }

Status exchange(std::uint16_t tick, Frame& frame) noexcept {
    const auto current = state.mode.load(std::memory_order_acquire);
    if (current == Mode::off) {
        fail(Failure::inactive);
        return Status::error;
    }
    if (state.failure.load(std::memory_order_relaxed) != Failure::none) return Status::error;
    if (current == Mode::session) {
        const auto status = tick_status(tick);
        if (status != Status::ready) return status;
        switch (state.server->serve(state.index, frame)) {
        case FrameServer::Result::finished: return Status::finished; // a bounded source has no such record: the replay-like end
        case FrameServer::Result::missing:
            fail(Failure::session_missing);
            return Status::error;
        case FrameServer::Result::ready: break;
        }
        if (!valid_frame(frame)) {
            fail(Failure::malformed_frame);
            return Status::error;
        }
        ++state.index;
        return Status::ready;
    }
    if (current == Mode::replay) {
        const auto status = tick_status(tick);
        if (status != Status::ready) return status;
        if (!decode(state.tape.data() + state.records_offset + state.index * record_size, frame)) {
            fail(Failure::malformed_frame);
            return Status::error;
        }
        if (overrides.any.load(std::memory_order_acquire)) apply_override(state.index, frame);
        ++state.index;
        return Status::ready;
    }
    if (!valid_frame(frame)) {
        fail(Failure::malformed_frame);
        return Status::error;
    }
    if (tick != static_cast<std::uint16_t>(state.start_tick + state.produced)) {
        fail(Failure::tick_sequence);
        return Status::error;
    }
    if (state.header_size + (state.produced + 1) * record_size + footer_size > max_tape_bytes) {
        fail(Failure::tape_full);
        return Status::error;
    }
    const auto head = state.head.load(std::memory_order_relaxed);
    if (head - state.tail.load(std::memory_order_acquire) == queue_capacity) {
        fail(Failure::queue_full);
        return Status::error;
    }
    encode(frame, state.queue[head % queue_capacity].bytes.data());
    state.head.store(head + 1, std::memory_order_release);
    ++state.produced;
    return Status::ready;
}

// The failure of the current/last session; empty if none.
std::string_view session_failure() noexcept {
    const auto failure = state.failure.load(std::memory_order_relaxed);
    if (failure == Failure::start) return state.start_error;
    return failure_text(failure);
}

// A rejected second start is observable here without disturbing the session.
std::string_view error() noexcept {
    const auto text = session_failure();
    return text.empty() ? std::string_view(state.rejected) : text;
}

void stop() noexcept {
    if (state.stopped) return;
    const auto current = state.mode.load(std::memory_order_relaxed);
    try {
        if (current == Mode::record || current == Mode::session) {
            state.stopping.store(true, std::memory_order_release);
            if (state.writer.joinable()) state.writer.join();
            finish_record();
            state.queue.reset();
            state.final_result.ticks = state.written.load(std::memory_order_relaxed);
        } else {
            if (state.index != state.count) fail(Failure::tape_ended);
            state.final_result.ticks = state.index;
            state.tape.clear();
            state.tape.shrink_to_fit();
        }
        state.final_result.mode = current;
        state.final_result.ok = state.failure.load(std::memory_order_relaxed) == Failure::none;
        state.final_result.tape_id = state.tape_id;
        state.final_result.content_hash = state.hash;
        state.final_result.frames = current == Mode::replay ? state.count : state.final_result.ticks;
        state.final_result.error = std::string(session_failure());
    } catch (...) {
        state.final_result.ok = false;
    }
    override_clear();
    state.server = nullptr;
    state.mode.store(Mode::off, std::memory_order_release);
    state.stopped = true;
}

Result result() {
    if (state.stopped && state.final_result.mode == Mode::off && state.final_result.error.empty()) {
        Result failed;
        failed.error = std::string(session_failure());
        return failed;
    }
    return state.final_result;
}

std::string provenance_json() {
    char id[17];
    std::string out = "{\"mode\":\"";
    out += mode_name(state.mode.load(std::memory_order_acquire));
    out += "\",\"format\":" + std::to_string(format_version);
    out += ",\"tape_id\":\"";
    out += hex(state.tape_id, id);
    out += "\",\"start_tick\":" + std::to_string(state.start_tick);
    out += ",\"rom_hash\":";
    json_string(out, state.identity.rom_hash);
    out += ",\"mods_hash\":";
    json_string(out, state.identity.mods_hash);
    out += ",\"build_version\":";
    json_string(out, state.identity.build_version);
    out += ",\"initial_save_hash\":";
    json_string(out, state.identity.initial_save_hash);
    out += ",\"initial_save_size\":" + std::to_string(state.identity.initial_save_size);
    out += ",\"build_hash\":";
    json_string(out, state.identity.build_hash);
    out += ",\"tape_build_version\":";
    json_string(out, state.tape_build_version);
    out += ",\"tape_build_hash\":";
    json_string(out, state.tape_build_hash);
    out += '}';
    return out;
}

std::string result_json() {
    const auto value = result();
    char hash[17];
    std::string out = "{\"mode\":\"";
    out += mode_name(value.mode);
    out += "\",\"tape_hash\":\"";
    out += hex(value.content_hash, hash);
    out += "\",\"frames\":" + std::to_string(value.frames);
    out += ",\"consumed\":" + std::to_string(value.ticks);
    out += ",\"complete\":";
    out += value.ok ? "true" : "false";
    out += ",\"error\":";
    json_string(out, value.error);
    out += '}';
    return out;
}

} // namespace sk2::input
