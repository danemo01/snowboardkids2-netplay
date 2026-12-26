#include "sk2_determinism.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace sk2::determinism {
namespace {

constexpr std::size_t queue_capacity = 128;
constexpr std::size_t event_queue_capacity = 8192;
constexpr std::size_t audit_queue_capacity = 16384;
constexpr std::uint64_t fnv_basis = UINT64_C(14695981039346656037);
constexpr std::uint64_t fnv_prime = UINT64_C(1099511628211);
constexpr std::array<std::string_view, 7> groups = {
    "configuration", "inputs", "rng", "physics", "progression", "items", "projectiles"
};

enum class Error : unsigned char {
    none, malformed_sample, malformed_event, guest_error, queue_full,
    event_queue_full, writer_error, empty, startup_error, audit_queue_full,
    audit_clock, malformed_audit
};

const char* reason(Error error) noexcept {
    switch (error) {
    case Error::none: return "";
    case Error::malformed_sample: return "malformed sample";
    case Error::malformed_event: return "malformed event";
    case Error::guest_error: return "guest capture error";
    case Error::queue_full: return "recorder queue full; ticks were not silently dropped";
    case Error::event_queue_full: return "recorder event queue full; events were not silently dropped";
    case Error::writer_error: return "recording output write, flush, or close failed";
    case Error::empty: return "no active race ticks recorded";
    case Error::startup_error: return "recorder startup failed";
    case Error::audit_queue_full: return "recorder audit queue full; audit is incomplete";
    case Error::audit_clock: return "input audit clock or boundary pairing mismatch";
    case Error::malformed_audit: return "malformed audit record";
    }
    return "unknown recorder error";
}

struct SampleSlot {
    std::uint64_t order = 0;
    // Numbered by the producer in record(), with the rest of its pairing state, so a checkpoint restore rewinds them.
    std::uint64_t race = 0, tick = 0;
    Sample sample;
};

struct EventSlot {
    std::uint64_t order = 0;
    Event event;
};

struct AuditSlot {
    std::uint64_t order = 0;
    Audit audit;
};

struct Recorder {
    std::unique_ptr<SampleSlot[]> queue;
    std::unique_ptr<EventSlot[]> event_queue;
    std::unique_ptr<AuditSlot[]> audit_queue;
    alignas(64) std::atomic<std::size_t> head{0};
    alignas(64) std::atomic<std::size_t> tail{0};
    alignas(64) std::atomic<std::size_t> event_head{0};
    alignas(64) std::atomic<std::size_t> event_tail{0};
    std::atomic<bool> accepting{false};
    alignas(64) std::atomic<std::size_t> audit_head{0};
    alignas(64) std::atomic<std::size_t> audit_tail{0};
    std::atomic<bool> stopping{false};
    std::atomic<Error> error{Error::none};
    std::atomic<bool> finished_complete{false};
    std::thread writer;
    std::FILE* file = nullptr;
    std::filesystem::path path;
    std::uint64_t ticks = 0;
    std::uint64_t events = 0;
    std::uint64_t audits = 0, input_before = 0, input_after = 0, deliveries = 0;
    std::uint64_t audit_hash = fnv_basis, clock_errors = 0;
    std::uint64_t next_input_frame = 0;
    bool awaiting_input_after = false, audit_overflow = false;
    std::uint64_t producer_order = 0;
    bool running = false;
    bool with_events = false;
    bool with_input = false;
    bool with_audits = false;
    bool producer_in_race = false;
    std::uint64_t race_entries = 0; // races entered since start(); the current or last race is number race_entries - 1
    std::uint64_t race_tick = 0;    // ticks published for the current race (the next tick's ordinal)
    std::uint64_t restores = 0;           // restore records written (writer thread)
    std::size_t header_version_offset = 0; // offset of the header's single version digit
    bool checkpoint_log = false;           // version 6 from the first byte: frontier/checkpoint/restore records

    ~Recorder();
};

static_assert(std::atomic<std::size_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<Error>::is_always_lock_free);
Recorder recorder;

// Written by the control thread; read by the writer after start()/stop()
// synchronize it. Neither is reset by start().
std::string input_provenance;
std::string input_result;

void fail(Error error) noexcept {
    auto expected = Error::none;
    recorder.error.compare_exchange_strong(expected, error, std::memory_order_relaxed);
    recorder.accepting.store(false, std::memory_order_release);
}

const char* event_kind_name(std::uint32_t kind) noexcept {
    switch (kind) {
#define SK2_DET_EVENT_NAME(name, value) case value: return #name;
        SK2_DET_EVENT_KINDS(SK2_DET_EVENT_NAME)
#undef SK2_DET_EVENT_NAME
    default: return nullptr;
    }
}

void append_number(std::string& text, std::uint64_t value) {
    char buffer[32];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    text.append(buffer, result.ptr);
}

// Preserve valid UTF-8, but reject invalid metadata rather than writing a log
// which a strict JSON reader cannot decode.
void append_string(std::string& text, std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    text += '"';
    for (std::size_t i = 0; i < value.size();) {
        const auto byte = static_cast<unsigned char>(value[i]);
        if (byte >= 0x80) {
            std::size_t count;
            std::uint32_t codepoint;
            std::uint32_t minimum;
            if (byte >= 0xc2 && byte <= 0xdf) {
                count = 2; codepoint = byte & 0x1f; minimum = 0x80;
            } else if (byte >= 0xe0 && byte <= 0xef) {
                count = 3; codepoint = byte & 0x0f; minimum = 0x800;
            } else if (byte >= 0xf0 && byte <= 0xf4) {
                count = 4; codepoint = byte & 0x07; minimum = 0x10000;
            } else {
                throw std::invalid_argument("invalid UTF-8 metadata");
            }
            if (value.size() - i < count) {
                throw std::invalid_argument("truncated UTF-8 metadata");
            }
            for (std::size_t j = 1; j < count; ++j) {
                const auto continuation = static_cast<unsigned char>(value[i + j]);
                if ((continuation & 0xc0) != 0x80) {
                    throw std::invalid_argument("invalid UTF-8 metadata");
                }
                codepoint = (codepoint << 6) | (continuation & 0x3f);
            }
            if (codepoint < minimum || codepoint > 0x10ffff ||
                (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
                throw std::invalid_argument("invalid UTF-8 metadata");
            }
            text.append(value.substr(i, count));
            i += count;
            continue;
        }
        ++i;
        switch (byte) {
        case '"': text += "\\\""; break;
        case '\\': text += "\\\\"; break;
        case '\b': text += "\\b"; break;
        case '\f': text += "\\f"; break;
        case '\n': text += "\\n"; break;
        case '\r': text += "\\r"; break;
        case '\t': text += "\\t"; break;
        default:
            if (byte < 0x20) {
                text += "\\u00";
                text += hex[byte >> 4];
                text += hex[byte & 15];
            } else {
                text += static_cast<char>(byte);
            }
        }
    }
    text += '"';
}

template <std::size_t N>
void append_schema(std::string& text, const std::array<FieldDescriptor, N>& fields) {
    text += '[';
    bool first = true;
    for (const auto& field : fields) {
        if (!first) text += ',';
        first = false;
        text += "{\"group\":";
        append_string(text, field.group);
        text += ",\"name\":";
        append_string(text, field.name);
        text += '}';
    }
    text += ']';
}

std::string make_header(const Metadata& metadata) {
    std::string text = "{\"type\":\"header\",\"format\":\"sk2-determinism\",\"version\":";
    text += metadata.audits ? (metadata.checkpoint ? "6" : "4") : (input_provenance.empty() ? (metadata.events ? "2" : "1") : "3");
    text += ",\"identity\":{\"build_hash\":";
    append_string(text, metadata.build_hash);
    text += ",\"rom_hash\":";
    append_string(text, metadata.rom_hash);
    text += ",\"mods_hash\":";
    append_string(text, metadata.mods_hash);
    text += ",\"build_version\":";
    append_string(text, metadata.build_version);
    text += "},\"platform\":{\"architecture\":";
    append_string(text, metadata.architecture);
    text += ",\"compiler\":";
    append_string(text, metadata.compiler);
    text += ",\"rounding_mode\":";
    char buffer[32];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), metadata.rounding_mode);
    text.append(buffer, result.ptr);
    text += "},\"scope\":\"selected race state; matching is not proof of full determinism\",\"schema\":{\"race\":";
    append_schema(text, race_fields);
    text += ",\"player\":";
    append_schema(text, player_fields);
    text += ",\"projectile\":";
    append_schema(text, projectile_fields);
    text += '}';
    if (metadata.events) {
        text += ",\"events\":{\"version\":1,\"kinds\":{";
        bool first = true;
#define SK2_DET_EVENT_KIND_SCHEMA(name, value) \
        do { \
            if (!first) text += ','; \
            first = false; \
            append_string(text, #value); \
            text += ":\"" #name "\""; \
        } while (false);
        SK2_DET_EVENT_KINDS(SK2_DET_EVENT_KIND_SCHEMA)
#undef SK2_DET_EVENT_KIND_SCHEMA
        text += "},\"fields\":[";
        first = true;
#define SK2_DET_EVENT_FIELD_SCHEMA(name) \
        do { \
            if (!first) text += ','; \
            first = false; \
            append_string(text, #name); \
        } while (false);
        SK2_DET_EVENT_FIELDS(SK2_DET_EVENT_FIELD_SCHEMA)
#undef SK2_DET_EVENT_FIELD_SCHEMA
        text += "],\"scope\":\"context only; raw guest IDs are recyclable; logging starts at "
                "first renderFrame with an initial cache snapshot; native static instruction hooks "
                "are pinned to the USA ROM; mods replacing instrumented functions can bypass hooks; "
                "task dispatch covers dropped-gold movement initialization only; task state and "
                "callback changes are covered globally\"}";
    }
    if (!input_provenance.empty()) {
        text += ",\"input\":";
        text += input_provenance;
    }
    if (metadata.audits) {
        text += ",\"audits\":{\"version\":1,\"scope\":\"first input prepare; earlier guest setup is not captured\","
                "\"clock\":\"absolute input boundary; boot=0; pre_input=n; post_input=n; selected render guest tick=(n+1) mod 65536\","
                "\"input_fields\":[\"fresh\",\"present_mask\",\"connected_mask\",\"pads\",\"derived\",\"physical\"],"
                "\"delivery_fields\":[\"source\",\"producer_role\",\"producer_thread\",\"producer_generation\",\"request\","
                "\"correlation\",\"attempt\",\"queue\",\"enqueued_generation\",\"queue_generation\",\"message\",\"jam\","
                "\"requeue\",\"outcome\",\"consumer_thread\",\"consumer_generation\",\"os_call\",\"drain\",\"context\"]}";
    }
    text += "}\n";
    return text;
}

bool write_text(std::string_view text) noexcept {
    return std::fwrite(text.data(), 1, text.size(), recorder.file) == text.size() &&
           !std::ferror(recorder.file);
}

std::size_t word_count(const Sample& sample) noexcept {
    return SK2_DET_RACE_WORDS +
        static_cast<std::size_t>(sample.racer_count) * SK2_DET_PLAYER_WORDS +
        static_cast<std::size_t>(sample.projectile_count) * SK2_DET_PROJECTILE_WORDS;
}

std::size_t group_index(std::string_view group) {
    for (std::size_t i = 0; i < groups.size(); ++i) {
        if (groups[i] == group) return i;
    }
    throw std::logic_error("unknown determinism schema group");
}

template <std::size_t N>
void hash_fields(const std::array<FieldDescriptor, N>& fields, const Sample& sample,
                 std::size_t& offset, std::array<std::uint64_t, groups.size()>& hashes) {
    for (const auto& field : fields) {
        auto& hash = hashes[group_index(field.group)];
        const auto value = sample.values[offset++];
        for (int shift = 24; shift >= 0; shift -= 8) {
            hash ^= (value >> shift) & 0xff;
            hash *= fnv_prime;
        }
    }
}

std::string make_tick(const Sample& sample, std::uint64_t race, std::uint64_t tick,
                      const std::array<bool, groups.size()>& present) {
    std::array<std::uint64_t, groups.size()> hashes;
    hashes.fill(fnv_basis);
    std::size_t offset = 0;
    hash_fields(race_fields, sample, offset, hashes);
    for (std::uint32_t i = 0; i < sample.racer_count; ++i) {
        hash_fields(player_fields, sample, offset, hashes);
    }
    for (std::uint32_t i = 0; i < sample.projectile_count; ++i) {
        hash_fields(projectile_fields, sample, offset, hashes);
    }

    std::string text;
    text.reserve(256 + offset * 11);
    text += "{\"type\":\"tick\",\"race\":";
    append_number(text, race);
    text += ",\"tick\":";
    append_number(text, tick);
    text += ",\"global_tick\":";
    append_number(text, sample.global_tick);
    if (recorder.with_audits) {
        text += ",\"frame\":";
        append_number(text, sample.absolute_frame);
        text += ",\"phase\":\"post_input\"";
    }
    text += ",\"racers\":";
    append_number(text, sample.racer_count);
    text += ",\"projectiles\":";
    append_number(text, sample.projectile_count);
    text += ",\"hashes\":{";
    bool first = true;
    constexpr char hex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < groups.size(); ++i) {
        if (!present[i]) continue;
        if (!first) text += ',';
        first = false;
        append_string(text, groups[i]);
        text += ":\"";
        for (int shift = 60; shift >= 0; shift -= 4) {
            text += hex[(hashes[i] >> shift) & 15];
        }
        text += '"';
    }
    text += "},\"values\":[";
    for (std::size_t i = 0; i < offset; ++i) {
        if (i != 0) text += ',';
        append_number(text, sample.values[i]);
    }
    text += "]}\n";
    return text;
}

std::string make_event(const Event& event, std::uint64_t sequence) {
    std::string text;
    text.reserve(640);
    text += "{\"type\":\"event\",\"seq\":";
    append_number(text, sequence);
    text += ",\"kind\":";
    append_string(text, event_kind_name(event.kind));
#define SK2_DET_EVENT_VALUE(name) \
    text += ",\"" #name "\":"; \
    append_number(text, event.name);
    SK2_DET_EVENT_FIELDS(SK2_DET_EVENT_VALUE)
#undef SK2_DET_EVENT_VALUE
    text += "}\n";
    return text;
}

const char* phase_name(AuditPhase phase) noexcept {
    switch (phase) {
    case AuditPhase::boot: return "boot";
    case AuditPhase::pre_input: return "pre_input";
    case AuditPhase::post_input: return "post_input";
    }
    return "";
}

void append_signed(std::string& text, std::int64_t value) {
    char buffer[32];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    text.append(buffer, result.ptr);
}

bool is_boundary(AuditKind kind) noexcept {
    return kind == AuditKind::restore || kind == AuditKind::frontier || kind == AuditKind::checkpoint;
}

// {"type":"restore|frontier|checkpoint","completed":n,"logical_vis":v}: exactly these keys in this order.
std::string make_boundary(const Audit& audit) {
    std::string text = "{\"type\":\"";
    text += audit.kind == AuditKind::frontier ? "frontier" : (audit.kind == AuditKind::checkpoint ? "checkpoint" : "restore");
    text += "\",\"completed\":";
    append_number(text, audit.frame);
    text += ",\"logical_vis\":";
    append_number(text, audit.logical_vis);
    text += "}\n";
    return text;
}

std::string make_audit(const Audit& audit, std::uint64_t seq) {
    std::string text = "{\"type\":\"";
    text += audit.kind == AuditKind::delivery ? "delivery" :
        (audit.kind == AuditKind::input_before ? "input_before" : "input_after");
    text += "\",\"seq\":";
    append_number(text, seq);
    text += ",\"frame\":";
    append_number(text, audit.frame);
    text += ",\"guest_tick\":";
    append_number(text, audit.guest_tick);
    text += ",\"phase\":\"";
    text += phase_name(audit.phase);
    text += '"';
    if (audit.kind != AuditKind::delivery) {
        const auto& input = audit.input();
        text += ",\"fresh\":";
        text += input.fresh ? "true" : "false";
        text += ",\"present_mask\":";
        append_number(text, input.present_mask);
        text += ",\"connected_mask\":";
        append_number(text, input.connected_mask);
        text += ",\"pads\":[";
        for (std::size_t i = 0; i < input.pads.size(); ++i) {
            const auto& pad = input.pads[i];
            if (i) text += ',';
            text += '[';
            append_number(text, pad.buttons);
            text += ',';
            append_signed(text, pad.x);
            text += ',';
            append_signed(text, pad.y);
            text += ',';
            append_number(text, pad.error);
            text += ']';
        }
        text += "],\"derived\":[";
        for (std::size_t i = 0; i < input.derived.size(); ++i) {
            const auto& derived = input.derived[i];
            if (i) text += ',';
            text += '[';
            append_signed(text, derived.x);
            text += ',';
            append_signed(text, derived.y);
            for (const auto value : {derived.held, derived.previous, derived.pressed, derived.repeated,
                                     static_cast<std::uint32_t>(derived.repeat_count)}) {
                text += ',';
                append_number(text, value);
            }
            text += ']';
        }
        text += "],\"physical\":{\"fresh\":";
        text += input.physical_fresh ? "true" : "false";
        text += ",\"pending\":";
        append_number(text, input.physical_pending);
        text += ",\"index\":";
        append_number(text, input.physical_index);
        text += '}';
    } else {
        const auto& delivery = audit.delivery();
#define SK2_AUDIT_NUMBER(field) text += ",\"" #field "\":"; append_number(text, delivery.field)
        SK2_AUDIT_NUMBER(source);
        SK2_AUDIT_NUMBER(producer_role);
        text += ",\"producer_thread\":";
        append_signed(text, delivery.producer_thread);
        SK2_AUDIT_NUMBER(producer_generation);
        SK2_AUDIT_NUMBER(request);
        SK2_AUDIT_NUMBER(correlation);
        SK2_AUDIT_NUMBER(attempt);
        SK2_AUDIT_NUMBER(queue);
        SK2_AUDIT_NUMBER(enqueued_generation);
        SK2_AUDIT_NUMBER(queue_generation);
        SK2_AUDIT_NUMBER(message);
        text += ",\"jam\":";
        text += delivery.jam ? "true" : "false";
        text += ",\"requeue\":";
        text += delivery.requeue ? "true" : "false";
        constexpr const char* outcomes[] = {"deliver", "requeue", "drop"};
        constexpr const char* contexts[] = {
            "drain", "wait", "timed_wait", "send", "jam", "drain_send", "drain_jam", "drain_recv"
        };
        text += ",\"outcome\":\"";
        text += outcomes[delivery.outcome];
        text += "\",\"consumer_thread\":";
        append_signed(text, delivery.consumer_thread);
        SK2_AUDIT_NUMBER(consumer_generation);
        SK2_AUDIT_NUMBER(os_call);
        SK2_AUDIT_NUMBER(drain);
        text += ",\"context\":\"";
        text += contexts[delivery.context];
        text += '"';
#undef SK2_AUDIT_NUMBER
    }
    text += "}\n";
    return text;
}

std::FILE* open_exclusive(const std::filesystem::path& path) noexcept {
#ifdef _WIN32
    const int fd = _wopen(path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                         _S_IREAD | _S_IWRITE);
    if (fd < 0) return nullptr;
    std::FILE* file = _fdopen(fd, "wb");
    if (!file && _close(fd) != 0) {
        std::fputs("SK2 determinism: close failed after fdopen failure\n", stderr);
    }
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) return nullptr;
    std::FILE* file = ::fdopen(fd, "wb");
    if (!file && ::close(fd) != 0) {
        std::fputs("SK2 determinism: close failed after fdopen failure\n", stderr);
    }
#endif
    return file;
}

// Keep a second reference to this exact file until fclose has succeeded. If
// closing the buffered stream fails after its true footer was flushed, revoke
// that footer through this descriptor instead of leaving a false success.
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
    return _chsize_s(descriptor, length) == 0;
#else
    if (length > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) return false;
    return ::ftruncate(descriptor, static_cast<off_t>(length)) == 0;
#endif
}

std::uint64_t file_position(std::FILE* file) noexcept {
#ifdef _WIN32
    const auto offset = _ftelli64(file);
#else
    const auto offset = ::ftello(file);
#endif
    return offset < 0 ? UINT64_MAX : static_cast<std::uint64_t>(offset);
}

void finish_file() noexcept {
    if (!recorder.file) return;
    bool footer_valid = true;
    if (recorder.with_audits) {
        if (recorder.input_before == 0 || recorder.input_before != recorder.input_after)
            fail(Error::empty);
    } else if (recorder.ticks == 0) fail(Error::empty);
    if (std::fflush(recorder.file) != 0) { fail(Error::writer_error); footer_valid = false; }
    const auto footer_offset = file_position(recorder.file);
    if (footer_offset == UINT64_MAX) { fail(Error::writer_error); footer_valid = false; }
    const int recovery = duplicate_file(recorder.file);
    if (recovery < 0) { fail(Error::writer_error); footer_valid = false; }

    // Failure formatting the footer must leave an incomplete, not successful,
    // file. In particular no exception escapes the writer thread or stop().
    try {
        const auto error = recorder.error.load(std::memory_order_relaxed);
        std::string footer = "{\"type\":\"end\",\"ticks\":";
        append_number(footer, recorder.ticks);
        if (recorder.with_events) {
            footer += ",\"events\":";
            append_number(footer, recorder.events);
        }
        footer += ",\"complete\":";
        footer += error == Error::none ? "true" : "false";
        if (error != Error::none) {
            footer += ",\"reason\":";
            append_string(footer, reason(error));
        }
        if (recorder.with_input && !input_result.empty()) {
            footer += ",\"input\":";
            footer += input_result;
        }
        if (recorder.with_audits) {
            footer += ",\"audits\":{\"records\":";
            append_number(footer, recorder.audits);
            footer += ",\"input_before\":";
            append_number(footer, recorder.input_before);
            footer += ",\"input_after\":";
            append_number(footer, recorder.input_after);
            footer += ",\"deliveries\":";
            append_number(footer, recorder.deliveries);
            char hash[32];
            std::snprintf(hash, sizeof(hash), "fnv1a64:%016llx",
                          static_cast<unsigned long long>(recorder.audit_hash));
            footer += ",\"hash\":\"";
            footer += hash;
            footer += "\",\"overflow\":";
            footer += recorder.audit_overflow ? "true" : "false";
            footer += ",\"clock_errors\":";
            append_number(footer, recorder.clock_errors);
            footer += '}';
        }
        footer += "}\n";
        if (!write_text(footer)) { fail(Error::writer_error); footer_valid = false; }
    } catch (...) {
        footer_valid = false;
        fail(Error::writer_error);
    }
    if (recorder.restores && footer_valid && !recorder.checkpoint_log) {
        // A log that contains a restore record is version 5: the digit has the same width, so patch it in place.
        if (std::fflush(recorder.file) != 0 || std::fseek(recorder.file, static_cast<long>(recorder.header_version_offset), SEEK_SET) != 0 ||
            std::fputc('5', recorder.file) == EOF) {
            fail(Error::writer_error);
            footer_valid = false;
        }
    }
    if (std::fflush(recorder.file) != 0) { fail(Error::writer_error); footer_valid = false; }
    if (std::fclose(recorder.file) != 0) { fail(Error::writer_error); footer_valid = false; }
    recorder.file = nullptr;

    if (!footer_valid &&
        recovery >= 0 && footer_offset != UINT64_MAX) {
        // Even a full disk can normally truncate: a missing footer is invalid.
        // This also removes a partially written footer after a write error.
        if (!revoke_footer(recovery, footer_offset)) {
            std::fputs("SK2 determinism: could not revoke failed output footer\n", stderr);
            std::error_code remove_error;
            std::filesystem::remove(recorder.path, remove_error);
            if (remove_error) {
                std::fputs("SK2 determinism: could not remove invalid recording\n", stderr);
            }
        } else {
            // A fixed-size stack buffer can still emit a false footer if a
            // consumer allocation failed. No further allocation is needed.
            char footer[384];
            const auto error = recorder.error.load(std::memory_order_relaxed);
            const int length = recorder.with_events
                ? std::snprintf(footer, sizeof(footer),
                    "{\"type\":\"end\",\"ticks\":%llu,\"events\":%llu,\"complete\":false,\"reason\":\"%s\"}\n",
                    static_cast<unsigned long long>(recorder.ticks),
                    static_cast<unsigned long long>(recorder.events), reason(error))
                : std::snprintf(footer, sizeof(footer),
                    "{\"type\":\"end\",\"ticks\":%llu,\"complete\":false,\"reason\":\"%s\"}\n",
                    static_cast<unsigned long long>(recorder.ticks), reason(error));
            if (length > 0 && static_cast<std::size_t>(length) < sizeof(footer)) {
#ifdef _WIN32
                const bool sought = _lseeki64(recovery, footer_offset, SEEK_SET) >= 0;
                const bool wrote = sought && _write(recovery, footer, length) == length;
#else
                const bool wrote = ::pwrite(recovery, footer, static_cast<std::size_t>(length),
                                             static_cast<off_t>(footer_offset)) == length;
#endif
                if (!wrote) {
                    std::fputs("SK2 determinism: could not write incomplete footer\n", stderr);
                }
            }
        }
    }
    if (recovery >= 0 && !close_descriptor(recovery)) {
        fail(Error::writer_error);
        // The last descriptor's close can itself report delayed I/O failure.
        // Remove the artifact rather than leave a complete:true claim behind.
        std::error_code error;
        std::filesystem::remove(recorder.path, error);
        if (error) {
            std::fputs("SK2 determinism: failed closing and removing invalid recording\n", stderr);
        }
    }
    recorder.finished_complete.store(
        recorder.error.load(std::memory_order_relaxed) == Error::none,
        std::memory_order_release);
}

void writer_main() noexcept {
    bool reported = false;
    bool output_failed = false;
    try {
        std::array<bool, groups.size()> present{};
        for (const auto& field : race_fields) present[group_index(field.group)] = true;
        for (const auto& field : player_fields) present[group_index(field.group)] = true;
        for (const auto& field : projectile_fields) present[group_index(field.group)] = true;
        for (;;) {
            const auto tail = recorder.tail.load(std::memory_order_relaxed);
            auto head = recorder.head.load(std::memory_order_acquire);
            auto event_tail = recorder.with_events
                ? recorder.event_tail.load(std::memory_order_relaxed) : 0;
            auto event_head = recorder.with_events
                ? recorder.event_head.load(std::memory_order_acquire) : 0;
            const auto audit_tail = recorder.with_audits
                ? recorder.audit_tail.load(std::memory_order_relaxed) : 0;
            auto audit_head = recorder.with_audits
                ? recorder.audit_head.load(std::memory_order_acquire) : 0;
            if (tail != head || event_tail != event_head || audit_tail != audit_head) {
                // An acquired publication observes every earlier producer
                // call, including publications to the other SPSC rings.
                head = recorder.head.load(std::memory_order_acquire);
                if (recorder.with_events) event_head = recorder.event_head.load(std::memory_order_acquire);
                if (recorder.with_audits) audit_head = recorder.audit_head.load(std::memory_order_acquire);
            }
            const bool have_sample = tail != head;
            const bool have_event = event_tail != event_head;
            const bool have_audit = audit_tail != audit_head;
            const auto sample_order = have_sample ? recorder.queue[tail % queue_capacity].order : UINT64_MAX;
            const auto event_order = have_event ? recorder.event_queue[event_tail % event_queue_capacity].order : UINT64_MAX;
            if (have_audit && recorder.audit_queue[audit_tail % audit_queue_capacity].order <
                    std::min(sample_order, event_order)) {
                const auto& audit = recorder.audit_queue[audit_tail % audit_queue_capacity].audit;
                if (!output_failed && is_boundary(audit.kind)) {
                    if (!write_text(make_boundary(audit))) {
                        fail(Error::writer_error);
                        output_failed = true;
                    } else if (audit.kind == AuditKind::restore) {
                        ++recorder.restores;
                    }
                } else if (!output_failed) {
                    const auto text = make_audit(audit, recorder.audits);
                    if (!write_text(text)) {
                        fail(Error::writer_error);
                        output_failed = true;
                    } else {
                        for (const unsigned char byte : text)
                            recorder.audit_hash = (recorder.audit_hash ^ byte) * fnv_prime;
                        ++recorder.audits;
                        if (audit.kind == AuditKind::input_before) ++recorder.input_before;
                        else if (audit.kind == AuditKind::input_after) ++recorder.input_after;
                        else ++recorder.deliveries;
                    }
                }
                recorder.audit_tail.store(audit_tail + 1, std::memory_order_release);
            } else
            if (have_event && (!have_sample ||
                recorder.event_queue[event_tail % event_queue_capacity].order <
                    recorder.queue[tail % queue_capacity].order)) {
                const auto& event = recorder.event_queue[event_tail % event_queue_capacity].event;
                if (!output_failed) {
                    if (!write_text(make_event(event, recorder.events))) {
                        fail(Error::writer_error);
                        output_failed = true;
                    } else {
                        ++recorder.events;
                    }
                }
                recorder.event_tail.store(event_tail + 1, std::memory_order_release);
            } else if (have_sample) {
                const auto& entry = recorder.queue[tail % queue_capacity];
                const auto& sample = entry.sample;
                // An inactive sample only marks a race's end for the producer's numbering: nothing is written for it.
                if (sample.race_active && !output_failed) {
                    if (!write_text(make_tick(sample, entry.race, entry.tick, present))) {
                        fail(Error::writer_error);
                        output_failed = true;
                    } else {
                        ++recorder.ticks;
                    }
                }
                recorder.tail.store(tail + 1, std::memory_order_release);
            } else if (recorder.stopping.load(std::memory_order_acquire)) {
                // stop() runs only after the producer has stopped publishing.
                // Its release synchronizes both final head publications.
                if (tail == recorder.head.load(std::memory_order_acquire) &&
                    (!recorder.with_events ||
                     event_tail == recorder.event_head.load(std::memory_order_acquire)) &&
                    (!recorder.with_audits ||
                     audit_tail == recorder.audit_head.load(std::memory_order_acquire))) break;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const auto error = recorder.error.load(std::memory_order_relaxed);
            if (error != Error::none && !reported) {
                std::fprintf(stderr, "SK2 determinism: %s; recording is incomplete\n", reason(error));
                reported = true;
            }
        }
    } catch (...) {
        fail(Error::writer_error);
        // The producer/control thread still owns final audit counters and
        // tape result strings. Even an allocation/formatting failure must
        // wait for stop()'s producer-join handoff before reading them.
        while (!recorder.stopping.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    finish_file();
    const auto error = recorder.error.load(std::memory_order_relaxed);
    if (error != Error::none && !reported) {
        std::fprintf(stderr, "SK2 determinism: %s; recording is incomplete\n", reason(error));
    }
}

// Boundary records (restore, frontier, checkpoint). A request made before the recorder starts (it starts at the first
// input prepare, after the first paused frontier) is held here when expect_checkpoint_log() announced a version 6 log,
// and start() writes the held records first, in order. The producer is always the execution-baton owner, so no lock.
struct HeldBoundary {
    AuditKind kind;
    std::uint64_t completed, logical_vis;
};
constexpr std::size_t held_capacity = 64;
std::array<HeldBoundary, held_capacity> held{};
std::size_t held_count = 0;
bool held_armed = false, held_lost = false;

bool push_boundary(AuditKind kind, std::uint64_t completed, std::uint64_t logical_vis) noexcept {
    const auto head = recorder.audit_head.load(std::memory_order_relaxed);
    const auto tail = recorder.audit_tail.load(std::memory_order_acquire);
    if (head - tail == audit_queue_capacity) {
        recorder.audit_overflow = true;
        fail(Error::audit_queue_full);
        return false;
    }
    auto& slot = recorder.audit_queue[head % audit_queue_capacity];
    slot.audit = Audit{kind};
    slot.audit.frame = completed;
    slot.audit.logical_vis = logical_vis;
    slot.order = recorder.producer_order++;
    recorder.audit_head.store(head + 1, std::memory_order_release);
    return true;
}

Recorder::~Recorder() {
    // A forgotten explicit stop still joins before destroying the queue.
    stop();
}

} // namespace

bool start(const std::filesystem::path& path, const Metadata& metadata) {
    if (recorder.running) {
        std::fputs("SK2 determinism: recorder already started; call stop first\n", stderr);
        return false;
    }
    recorder.finished_complete.store(false, std::memory_order_relaxed);
    recorder.accepting.store(false, std::memory_order_relaxed);
    recorder.error.store(Error::none, std::memory_order_relaxed);
    recorder.stopping.store(false, std::memory_order_relaxed);
    recorder.head.store(0, std::memory_order_relaxed);
    recorder.tail.store(0, std::memory_order_relaxed);
    recorder.event_head.store(0, std::memory_order_relaxed);
    recorder.event_tail.store(0, std::memory_order_relaxed);
    recorder.audit_head.store(0, std::memory_order_relaxed);
    recorder.audit_tail.store(0, std::memory_order_relaxed);
    recorder.ticks = 0;
    recorder.events = 0;
    recorder.audits = recorder.input_before = recorder.input_after = recorder.deliveries = 0;
    recorder.audit_hash = fnv_basis;
    recorder.clock_errors = recorder.next_input_frame = 0;
    recorder.awaiting_input_after = recorder.audit_overflow = false;
    recorder.producer_order = 0;
    recorder.restores = 0;
    recorder.with_events = metadata.events;
    recorder.with_input = !input_provenance.empty();
    recorder.with_audits = metadata.audits;
    recorder.producer_in_race = false;
    recorder.race_entries = recorder.race_tick = 0;
    recorder.checkpoint_log = metadata.audits && metadata.checkpoint;
    // Whatever happens below, the held boundary records are consumed by this start (or dropped with its failure).
    struct HeldGuard {
        ~HeldGuard() { held_count = 0; held_armed = held_lost = false; }
    } held_guard;
    try {
        const auto header = make_header(metadata);
        recorder.header_version_offset = header.find("\"version\":") + std::strlen("\"version\":");
        recorder.queue = std::make_unique<SampleSlot[]>(queue_capacity);
        if (metadata.events) {
            recorder.event_queue = std::make_unique<EventSlot[]>(event_queue_capacity);
        }
        if (metadata.audits) recorder.audit_queue = std::make_unique<AuditSlot[]>(audit_queue_capacity);
        recorder.path = path;
        recorder.file = open_exclusive(path);
        if (!recorder.file) {
            std::fprintf(stderr, "SK2 determinism: exclusive output creation failed: %s\n", std::strerror(errno));
            recorder.queue.reset();
            recorder.event_queue.reset();
            recorder.audit_queue.reset();
            return false;
        }
        if (!write_text(header) || std::fflush(recorder.file) != 0) {
            fail(Error::writer_error);
            finish_file();
            recorder.queue.reset();
            recorder.event_queue.reset();
            recorder.audit_queue.reset();
            std::fputs("SK2 determinism: could not write recording header\n", stderr);
            return false;
        }
        recorder.running = true;
        // Publish before starting the consumer, so an immediate writer failure
        // cannot be overwritten by a later accepting=true store.
        recorder.accepting.store(true, std::memory_order_release);
        if (metadata.audits) {
            for (std::size_t index = 0; index < held_count; ++index) {
                const auto& entry = held[index];
                if (entry.kind != AuditKind::restore && !recorder.checkpoint_log) continue;
                push_boundary(entry.kind, entry.completed, entry.logical_vis);
            }
            if (held_lost) { recorder.audit_overflow = true; fail(Error::audit_queue_full); }
        }
        recorder.writer = std::thread(writer_main);
        return true;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "SK2 determinism: startup failed: %s\n", error.what());
    } catch (...) {
        std::fputs("SK2 determinism: startup failed\n", stderr);
    }
    fail(Error::startup_error);
    finish_file();
    recorder.running = false;
    recorder.queue.reset();
    recorder.event_queue.reset();
    recorder.audit_queue.reset();
    return false;
}

bool enabled() noexcept {
    return recorder.accepting.load(std::memory_order_acquire);
}

bool events_enabled() noexcept {
    return enabled() && recorder.with_events;
}

bool audits_enabled() noexcept {
    return enabled() && recorder.with_audits;
}

void audit_clock_error() noexcept {
    if (!audits_enabled()) return;
    ++recorder.clock_errors;
    fail(Error::audit_clock);
}

void audit_overflow_error() noexcept {
    if (!audits_enabled()) return;
    recorder.audit_overflow = true;
    fail(Error::audit_queue_full);
}

bool restore_marker_available() noexcept { return !recorder.running || recorder.with_audits; }

namespace {
bool record_boundary(AuditKind kind, std::uint64_t completed, std::uint64_t logical_vis) noexcept {
    if (!recorder.running) {
        if (!held_armed) return false;
        if (held_count == held.size()) { held_lost = true; return false; }
        held[held_count++] = {kind, completed, logical_vis};
        return true;
    }
    if (!audits_enabled()) return false;
    if (kind != AuditKind::restore && !recorder.checkpoint_log) return false;
    return push_boundary(kind, completed, logical_vis);
}
} // namespace

bool record_restore(std::uint64_t completed, std::uint64_t logical_vis) noexcept {
    return record_boundary(AuditKind::restore, completed, logical_vis);
}
bool record_frontier(std::uint64_t completed, std::uint64_t logical_vis) noexcept {
    return record_boundary(AuditKind::frontier, completed, logical_vis);
}
bool record_checkpoint(std::uint64_t completed, std::uint64_t logical_vis) noexcept {
    return record_boundary(AuditKind::checkpoint, completed, logical_vis);
}
void expect_checkpoint_log() noexcept {
    held_armed = true;
    held_count = 0;
    held_lost = false;
}

Pairing pairing_get() noexcept {
    return {recorder.next_input_frame, recorder.awaiting_input_after, recorder.producer_in_race,
            recorder.race_entries, recorder.race_tick};
}
void pairing_set(const Pairing& pairing) noexcept {
    recorder.next_input_frame = pairing.next_input_frame;
    recorder.awaiting_input_after = pairing.awaiting_input_after;
    recorder.producer_in_race = pairing.producer_in_race;
    recorder.race_entries = pairing.race_entries;
    recorder.race_tick = pairing.race_tick;
}

void record_audit(const Audit& audit) noexcept {
    if (!audits_enabled()) return;
    if ((audit.kind == AuditKind::delivery && !std::holds_alternative<DeliveryAudit>(audit.payload)) ||
        (audit.kind != AuditKind::delivery && !std::holds_alternative<InputAudit>(audit.payload)) ||
        static_cast<unsigned>(audit.kind) > static_cast<unsigned>(AuditKind::delivery)) {
        fail(Error::malformed_audit);
        return;
    }
    if (audit.kind == AuditKind::delivery) {
        if (audit.delivery().outcome > 2 || audit.delivery().context > 7 ||
            static_cast<unsigned>(audit.phase) > 2) {
            fail(Error::malformed_audit);
            return;
        }
    } else {
        const bool before = audit.kind == AuditKind::input_before;
        if ((before && recorder.awaiting_input_after) ||
            (!before && !recorder.awaiting_input_after) ||
            audit.frame != recorder.next_input_frame ||
            audit.guest_tick != static_cast<std::uint16_t>(audit.frame) ||
            audit.phase != (before ? AuditPhase::pre_input : AuditPhase::post_input)) {
            audit_clock_error();
            return;
        }
        recorder.awaiting_input_after = before;
        if (!before) ++recorder.next_input_frame;
    }
    const auto head = recorder.audit_head.load(std::memory_order_relaxed);
    const auto tail = recorder.audit_tail.load(std::memory_order_acquire);
    if (head - tail == audit_queue_capacity) {
        recorder.audit_overflow = true;
        fail(Error::audit_queue_full);
        return;
    }
    auto& slot = recorder.audit_queue[head % audit_queue_capacity];
    slot.audit = audit;
    slot.order = recorder.producer_order++;
    recorder.audit_head.store(head + 1, std::memory_order_release);
}

void record(const Sample& sample) noexcept {
    if (!enabled()) return;
    if (sample.error != 0) {
        fail(Error::guest_error);
        return;
    }
    if (sample.race_active > 1 || sample.racer_count > SK2_DET_MAX_RACERS ||
        sample.projectile_count > SK2_DET_MAX_PROJECTILES) {
        fail(Error::malformed_sample);
        return;
    }
    // Repeated inactive frames contain no diagnostic tick. Publish only the
    // first transition so long menu/idling periods cannot fill the queue.
    if (!sample.race_active && !recorder.producer_in_race) return;
    const auto head = recorder.head.load(std::memory_order_relaxed);
    const auto tail = recorder.tail.load(std::memory_order_acquire);
    if (head - tail == queue_capacity) {
        fail(Error::queue_full);
        return;
    }
    auto& entry = recorder.queue[head % queue_capacity];
    auto& slot = entry.sample;
    slot.global_tick = sample.global_tick;
    slot.absolute_frame = sample.absolute_frame;
    slot.race_active = sample.race_active;
    slot.racer_count = sample.racer_count;
    slot.projectile_count = sample.projectile_count;
    slot.error = sample.error;
    if (sample.race_active) {
        // A race entry starts a new race at tick 0. Numbering lives here, with producer_in_race, rather than in the
        // writer: a restore across a race boundary then relabels exactly as a fresh run would.
        if (!recorder.producer_in_race) {
            ++recorder.race_entries;
            recorder.race_tick = 0;
        }
        entry.race = recorder.race_entries - 1;
        entry.tick = recorder.race_tick++;
        const auto count = word_count(sample);
        std::memcpy(slot.values.data(), sample.values.data(), count * sizeof(std::uint32_t));
    }
    entry.order = recorder.producer_order++;
    recorder.head.store(head + 1, std::memory_order_release);
    recorder.producer_in_race = sample.race_active != 0;
}

void record_event(const Event& event) noexcept {
    if (!events_enabled()) return;
    if (!event_kind_name(event.kind)) {
        fail(Error::malformed_event);
        return;
    }
    const auto head = recorder.event_head.load(std::memory_order_relaxed);
    const auto tail = recorder.event_tail.load(std::memory_order_acquire);
    if (head - tail == event_queue_capacity) {
        fail(Error::event_queue_full);
        return;
    }
    auto& slot = recorder.event_queue[head % event_queue_capacity];
    slot.event = event;
    slot.order = recorder.producer_order++;
    recorder.event_head.store(head + 1, std::memory_order_release);
}

void stop() noexcept {
    if (!recorder.running) return;
    recorder.accepting.store(false, std::memory_order_release);
    recorder.stopping.store(true, std::memory_order_release);
    if (recorder.writer.joinable()) recorder.writer.join();
    recorder.running = false;
    recorder.queue.reset();
    recorder.event_queue.reset();
    recorder.audit_queue.reset();
}

namespace {
// One line, a single JSON object, valid UTF-8: reuse the string validator.
bool valid_json_object(std::string_view json) {
    if (json.size() < 2 || json.front() != '{' || json.back() != '}') return false;
    for (const char c : json) {
        if (static_cast<unsigned char>(c) < 0x20) return false;
    }
    try {
        std::string scratch;
        append_string(scratch, json);
    } catch (...) {
        return false;
    }
    return true;
}
} // namespace

bool set_input_provenance(std::string_view json) {
    input_provenance.clear();
    if (json.empty()) return true;
    if (!valid_json_object(json)) return false;
    input_provenance.assign(json);
    return true;
}

bool set_input_result(std::string_view json) {
    input_result.clear();
    if (json.empty()) return true;
    if (!valid_json_object(json)) return false;
    input_result.assign(json);
    return true;
}

bool complete() noexcept {
    return recorder.finished_complete.load(std::memory_order_acquire);
}

} // namespace sk2::determinism
