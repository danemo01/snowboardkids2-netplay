#include "sk2_determinism_bridge.hpp"
#include "sk2_determinism.hpp"
#include "sk2_input.hpp"
#include "sk2_input_bridge.hpp"
#include "sk2_rollback.hpp"
#include "sk2_determinism_audit_bridge.hpp"
#include "sk2_scheduler_timeline.hpp"
#include "ultramodern/frame_step.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "librecomp/game.hpp"
#include "librecomp/files.hpp"
#include "librecomp/mods.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace {

constexpr uint64_t hash_basis = 14695981039346656037ULL;
constexpr uint64_t hash_prime = 1099511628211ULL;
std::map<std::string, std::string> embedded_hashes;
bool audit_requested = false;

void hash_bytes(uint64_t& hash, std::span<const uint8_t> bytes) {
    for (uint8_t byte : bytes) hash = (hash ^ byte) * hash_prime;
}

std::string hash_text(uint64_t hash) {
    char text[25];
    std::snprintf(text, sizeof(text), "fnv1a64:%016llx", static_cast<unsigned long long>(hash));
    return text;
}

std::string fingerprint(std::span<const uint8_t> bytes) {
    uint64_t hash = hash_basis;
    hash_bytes(hash, bytes);
    return hash_text(hash);
}

std::string file_fingerprint(const std::filesystem::path& path) {
#ifdef _WIN32
    FILE* file = _wfopen(path.c_str(), L"rb");
#else
    FILE* file = std::fopen(path.c_str(), "rb");
#endif
    if (file == nullptr) throw std::runtime_error("cannot fingerprint file: " + path.string());
    uint64_t hash = hash_basis;
    std::array<uint8_t, 16384> bytes;
    size_t size;
    while ((size = std::fread(bytes.data(), 1, bytes.size(), file)) != 0) {
        hash_bytes(hash, std::span(bytes.data(), size));
    }
    const bool read_failed = std::ferror(file) != 0;
    const bool close_failed = std::fclose(file) != 0;
    if (read_failed || close_failed) throw std::runtime_error("cannot read fingerprint: " + path.string());
    return hash_text(hash);
}

std::string path_fingerprint(const std::filesystem::path& path) {
    if (std::filesystem::is_regular_file(path)) return file_fingerprint(path);
    if (!std::filesystem::is_directory(path)) throw std::runtime_error("mod path is missing: " + path.string());
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(path)) {
        if (entry.is_symlink()) throw std::runtime_error("symlink in loose mod: " + entry.path().string());
        if (entry.is_regular_file()) files.push_back(entry.path().lexically_relative(path));
    }
    std::sort(files.begin(), files.end());
    nlohmann::json manifest = nlohmann::json::array();
    for (const auto& file : files) manifest.push_back({file.generic_string(), file_fingerprint(path / file)});
    const std::string text = manifest.dump();
    return fingerprint({reinterpret_cast<const uint8_t*>(text.data()), text.size()});
}

std::filesystem::path executable_path() {
#if defined(_WIN32)
    std::vector<wchar_t> path(1024);
    for (;;) {
        const DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (size == 0) throw std::runtime_error("cannot find executable for fingerprint");
        if (size < path.size()) return std::filesystem::path(std::wstring(path.data(), size));
        path.resize(path.size() * 2);
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> path(size);
    if (_NSGetExecutablePath(path.data(), &size) != 0) throw std::runtime_error("cannot find executable for fingerprint");
    return std::filesystem::canonical(path.data());
#else
    return std::filesystem::read_symlink("/proc/self/exe");
#endif
}

std::string mod_fingerprint() {
    auto mods = recomp::mods::get_all_mod_details(recomp::current_mod_game_id());
    std::sort(mods.begin(), mods.end(), [](const auto& left, const auto& right) {
        const auto l = recomp::mods::get_mod_order_index(left.mod_id);
        const auto r = recomp::mods::get_mod_order_index(right.mod_id);
        return l == r ? left.mod_id < right.mod_id : l < r;
    });
    nlohmann::json manifest = nlohmann::json::array();
    for (const auto& mod : mods) {
        if (!recomp::mods::is_mod_enabled(mod.mod_id) && !recomp::mods::is_mod_auto_enabled(mod.mod_id)) continue;
        nlohmann::json config = nlohmann::json::object();
        for (const auto& option : recomp::mods::get_mod_config_schema(mod.mod_id).options) {
            const auto value = recomp::mods::get_mod_config_value(mod.mod_id, option.id);
            config[option.id] = std::visit([](const auto& v) -> nlohmann::json {
                if constexpr (std::is_same_v<std::decay_t<decltype(v)>, std::monostate>) return nullptr;
                else return v;
            }, value);
        }
        const auto path = recomp::mods::get_mod_filename(mod.mod_id);
        std::string content;
        if (!path.empty()) content = path_fingerprint(path);
        else {
            const auto embedded = embedded_hashes.find(mod.mod_id);
            if (embedded == embedded_hashes.end()) throw std::runtime_error("unknown embedded mod: " + mod.mod_id);
            content = embedded->second;
        }
        manifest.push_back({{"id", mod.mod_id}, {"version", mod.version.to_string()},
                            {"order", recomp::mods::get_mod_order_index(mod.mod_id)},
                            {"content", content}, {"config", config}});
    }
    const std::string text = manifest.dump();
    return fingerprint({reinterpret_cast<const uint8_t*>(text.data()), text.size()});
}

const char* environment(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' ? value : nullptr;
}

// SK2_CHECKPOINT=1 (sk2::checkpoint::start() rejects any other value and every misconfiguration; a log without
// SK2_CHECKPOINT is unchanged: version 4, no boundary records).
bool checkpoint_requested() {
    const char* value = environment("SK2_CHECKPOINT");
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

const sk2::determinism::Metadata& session_metadata() {
    // First use is after the runtime has loaded enabled mods and initial saves.
    static const auto metadata = [] {
        sk2::determinism::Metadata metadata;
        metadata.build_hash = file_fingerprint(executable_path());
        metadata.rom_hash = fingerprint(recomp::get_rom());
        metadata.mods_hash = mod_fingerprint();
        metadata.build_version = recomp::get_project_version().to_string();
        const char* events = environment("SK2_DETERMINISM_EVENTS");
        metadata.events = events != nullptr && events[0] == '1' && events[1] == '\0';
        metadata.audits = audit_requested;
        metadata.checkpoint = audit_requested && checkpoint_requested();
#if defined(__aarch64__) || defined(_M_ARM64)
        metadata.architecture = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
        metadata.architecture = "x86_64";
#else
        metadata.architecture = "other";
#endif
#ifdef __clang__
        metadata.compiler = "Clang " __clang_version__;
#elif defined(__GNUC__)
        metadata.compiler = "GCC " __VERSION__;
#elif defined(_MSC_VER)
        metadata.compiler = "MSVC " + std::to_string(_MSC_VER);
#else
        metadata.compiler = "unknown";
#endif
        metadata.rounding_mode = static_cast<int>(get_cop1_cs());
        return metadata;
    }();
    return metadata;
}

struct InputSession {
    bool boot_seen = false;
    bool requested = false;
    bool prepared = false;
    bool failed = false;
    bool allow_build_difference = false;
    bool save_absent = false;
    std::filesystem::path record_path;
    std::filesystem::path replay_path;
    sk2::input::Identity identity;
};
InputSession input_session;

void initialize_input_identity() {
    const auto& metadata = session_metadata();
    auto& identity = input_session.identity;
    identity.rom_hash = metadata.rom_hash;
    identity.mods_hash = metadata.mods_hash;
    identity.build_hash = metadata.build_hash;
    identity.build_version = metadata.build_version;
    if (recomp::get_save_type() != recomp::SaveType::Eep4k) {
        throw std::runtime_error("input tapes require the game's 4K EEPROM image");
    }
    // Match runtime read_save_file(): primary or .bak, zero-filled missing or
    // short image, and ignore bytes beyond the effective Eep4k save size.
    std::array<std::uint8_t, 0x200> image{};
    if (recomp::save_in_memory()) { // the run starts from the zero save and never reads the file (recomp::set_save_in_memory)
        input_session.save_absent = true;
    } else {
        auto file = recomp::open_input_file_with_backup(
            ultramodern::get_save_file_path(), std::ios_base::binary);
        input_session.save_absent = !file.good();
        if (file.good()) {
            file.read(reinterpret_cast<char*>(image.data()), image.size());
            if (file.bad()) throw std::runtime_error("cannot read initial EEPROM image");
        }
    }
    identity.initial_save_hash = fingerprint(image);
    identity.initial_save_size = static_cast<std::uint32_t>(image.size());
}

void initialize_recording() {
    static bool attempted = false;
    if (attempted) return;
    attempted = true;
    const char* path = environment("SK2_DETERMINISM_LOG");
    if (path == nullptr) return;
    try {
        sk2::determinism::start(std::filesystem::path(reinterpret_cast<const char8_t*>(path)), session_metadata());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Determinism recording not started: %s\n", error.what());
    }
}

void delivery_audit(void*, std::uint8_t* rdram, const ultramodern::MessageDelivery& delivery) noexcept {
    if (!sk2::determinism::audits_enabled()) return;
    if (delivery.registry_overflow) {
        sk2::determinism::audit_overflow_error();
        return;
    }
    sk2::determinism::Audit audit{sk2::determinism::AuditKind::delivery};
    sk2::determinism::stamp_audit(rdram, audit);
    auto& out = audit.delivery();
    out.source = delivery.source;
    out.producer_role = static_cast<std::uint8_t>(delivery.producer.role);
    out.producer_thread = delivery.producer.thread;
    out.producer_generation = delivery.producer.generation;
    out.request = delivery.request;
    out.correlation = delivery.correlation;
    out.attempt = delivery.attempt;
    out.queue = delivery.queue;
    out.enqueued_generation = delivery.enqueued_generation;
    out.queue_generation = delivery.queue_generation;
    out.message = delivery.message;
    out.jam = delivery.jam;
    out.requeue = delivery.requeue;
    out.outcome = static_cast<std::uint8_t>(delivery.outcome);
    out.context = static_cast<std::uint8_t>(delivery.context);
    out.consumer_thread = delivery.consumer.thread;
    out.consumer_generation = delivery.consumer.generation;
    out.os_call = delivery.os_call;
    out.drain = delivery.drain;
    sk2::determinism::record_audit(audit);
}

} // namespace

void sk2::determinism::install_delivery_audits() noexcept {
    const char* timeline = environment("SK2_SCHEDULER_LOG");
    const char* limit = environment("SK2_SCHEDULER_LAST_FRAME");
    if (timeline) {
        try {
            std::uint64_t last_frame = 2;
            if (limit) {
                const auto end = limit + std::char_traits<char>::length(limit);
                const auto parsed = std::from_chars(limit, end, last_frame);
                if (parsed.ec != std::errc{} || parsed.ptr != end || last_frame > scheduler_last_frame_max)
                    throw std::runtime_error("SK2_SCHEDULER_LAST_FRAME must be decimal in 0..4611686018427387902");
            }
            start_scheduler_timeline(std::filesystem::path(reinterpret_cast<const char8_t*>(timeline)), last_frame,
                environment("SK2_DETERMINISM_LOG") ? environment("SK2_DETERMINISM_LOG") : "");
        } catch (const std::exception& error) {
            std::fprintf(stderr, "SK2 scheduler: recording not started: %s\n", error.what());
        }
    } else if (limit) std::fputs("SK2 scheduler: SK2_SCHEDULER_LAST_FRAME requires SK2_SCHEDULER_LOG\n", stderr);
    const char* audits = environment("SK2_DETERMINISM_AUDITS");
    if (!audits) return;
    if (audits[0] != '1' || audits[1] != '\0' || !environment("SK2_DETERMINISM_LOG")) {
        std::fputs("SK2 determinism: SK2_DETERMINISM_AUDITS must be 1 and requires SK2_DETERMINISM_LOG; audits disabled\n", stderr);
        return;
    }
    audit_requested = true;
    // The recorder starts at the first input prepare, after the first paused frontier: boundary records requested by a
    // checkpoint run before that are held and written first, so the log has no gap at frontier 0.
    if (checkpoint_requested()) sk2::determinism::expect_checkpoint_log();
    ultramodern::set_message_delivery_observer(delivery_audit, nullptr);
}

void sk2::determinism::uninstall_delivery_audits() noexcept {
    stop_scheduler_timeline(ultramodern::message_observer_overflowed());
    if (ultramodern::message_observer_overflowed()) audit_overflow_error();
    ultramodern::set_message_delivery_observer(nullptr, nullptr);
}

void sk2::determinism::remember_embedded_mod(const char* id, const uint8_t* data, size_t size) {
    if (environment("SK2_DETERMINISM_LOG") != nullptr ||
        environment("SK2_INPUT_RECORD") != nullptr || environment("SK2_INPUT_REPLAY") != nullptr ||
        environment("SK2_ROLLBACK_SESSION") != nullptr) {
        embedded_hashes.emplace(id, fingerprint({data, size}));
    }
}

sk2::determinism::InputSessionView sk2::determinism::input_session_view() noexcept {
    return {input_session.boot_seen, input_session.requested, input_session.prepared, input_session.failed};
}

void sk2::determinism::build_identity(std::string& build_hash, std::string& build_version) {
    static const std::string fingerprint_of_this_program = file_fingerprint(executable_path()); // the same call as session_metadata()'s
    build_hash = fingerprint_of_this_program;
    build_version = recomp::get_project_version().to_string();
}

bool sk2::determinism::finish_input_session() {
    if (!input_session.requested) return true;
    sk2::input::stop();
    const bool reported = sk2::determinism::set_input_result(sk2::input::result_json());
    const auto result = sk2::input::result();
    const bool ok = input_session.prepared && !input_session.failed && result.ok && reported;
    if (!ok) {
        std::fprintf(stderr, "Input session incomplete: %s\n",
            result.error.empty() ? "boot failed or replay stopped before its end" : result.error.c_str());
    }
    return ok;
}

extern "C" void sk2_input_abort() {
    // quit() signals the native main loop. This exception is handled by the
    // runtime's normal guest-thread cleanup path (_thread_func / boot entry).
    // It unwinds mainThreadEntrypoint before derivation or a simulation tick.
    ultramodern::quit();
    throw ultramodern::thread_terminated{};
}

extern "C" void sk2_input_boot(uint8_t*, recomp_context*) {
    const char* record = environment("SK2_INPUT_RECORD");
    const char* replay = environment("SK2_INPUT_REPLAY");
    const bool session = sk2::rollback::requested();
    if (input_session.boot_seen) {
        if (input_session.requested) {
            input_session.failed = true;
            std::fprintf(stderr, "Input tapes cannot re-arm during a guest session\n");
            sk2_input_abort();
        }
        return;
    }
    input_session.boot_seen = true;
    input_session.requested = record != nullptr || replay != nullptr || session;
    if (!input_session.requested) return;
    try {
        if (record != nullptr && replay != nullptr) {
            throw std::runtime_error("SK2_INPUT_RECORD and SK2_INPUT_REPLAY are mutually exclusive");
        }
        if (session && (record != nullptr || replay != nullptr)) {
            throw std::runtime_error("SK2_ROLLBACK_SESSION excludes SK2_INPUT_RECORD and SK2_INPUT_REPLAY");
        }
        const char* allow = environment("SK2_INPUT_ALLOW_BUILD_DIFFERENCE");
        if (allow != nullptr && (allow[0] != '1' || allow[1] != '\0')) {
            throw std::runtime_error("SK2_INPUT_ALLOW_BUILD_DIFFERENCE must be 1 when set");
        }
        input_session.allow_build_difference = allow != nullptr;
        if (record != nullptr) input_session.record_path = std::filesystem::path(reinterpret_cast<const char8_t*>(record));
        if (replay != nullptr) input_session.replay_path = std::filesystem::path(reinterpret_cast<const char8_t*>(replay));
        initialize_input_identity();
    } catch (const std::exception& error) {
        input_session.failed = true;
        std::fprintf(stderr, "Input boot failed: %s\n", error.what());
        sk2_input_abort();
    }
}

extern "C" void sk2_input_prepare(uint8_t* rdram, recomp_context*) {
    if (!ultramodern::frame_step::enabled()) sk2::determinism::scheduler_input_prepare();
    if (!input_session.requested) {
        ultramodern::frame_step::input_boundary(rdram);
        if (ultramodern::frame_step::enabled()) sk2::determinism::scheduler_input_prepare();
        if (audit_requested) initialize_recording();
        sk2::determinism::prepare_input_audit(rdram);
        return;
    }
    try {
        const auto tick = MEM_HU(0, static_cast<gpr>(static_cast<std::int32_t>(0x8009ADE0)));
        if (!input_session.prepared) {
            if (!sk2::input::guest_boot_valid(rdram)) {
                throw std::runtime_error("input tape requires boot tick zero and initialized input buffers");
            }
            const bool session = sk2::rollback::requested();
            std::string session_error;
            const bool started = session
                ? sk2::rollback::begin(input_session.identity, tick, input_session.allow_build_difference, session_error)
                : input_session.replay_path.empty()
                ? sk2::input::start_record(input_session.record_path, input_session.identity, tick)
                : sk2::input::start_replay(input_session.replay_path, input_session.identity,
                                          input_session.allow_build_difference, tick);
            if (!started) throw std::runtime_error(session ? session_error : std::string(sk2::input::error()));
            input_session.prepared = true;
            auto provenance = nlohmann::json::parse(sk2::input::provenance_json());
            const auto byte = [rdram](std::uint32_t at) {
                return MEM_BU(0, static_cast<gpr>(static_cast<std::int32_t>(at)));
            };
            provenance["boot"] = {
                {"physical_present_mask", byte(0x8008FE8E)},
                {"physical_connected_mask", byte(0x800A9018)},
                {"physical_read_pending", byte(0x800A1C98)},
                {"physical_command_index", MEM_HU(0, static_cast<gpr>(static_cast<std::int32_t>(0x8008FE8C)))},
                {"initial_frame", 1}, {"initial_completed_frame", 0},
                {"save_absent", input_session.save_absent}
            };
            if (!sk2::determinism::set_input_provenance(provenance.dump())) {
                throw std::runtime_error("cannot publish input tape provenance");
            }
        }
        const auto status = sk2::input::tick_status(tick);
        if (status == sk2::input::Status::error) {
            throw std::runtime_error(std::string(sk2::input::error()));
        }
        if (status == sk2::input::Status::finished) sk2_input_abort();
    } catch (const ultramodern::thread_terminated&) {
        throw;
    } catch (const std::exception& error) {
        input_session.failed = true;
        std::fprintf(stderr, "Input session failed: %s\n", error.what());
        // A live rollback session that is refused before it begins stays open, halted, so that the frontend can show the
        // reason; the guest then parks at its first boundary for good (nothing grants a frame) and the player quits.
        if (!(sk2::rollback::requested() && !input_session.prepared && sk2::rollback::hold_refusal(error.what()))) sk2_input_abort();
    }
    ultramodern::frame_step::input_boundary(rdram);
    if (ultramodern::frame_step::enabled()) sk2::determinism::scheduler_input_prepare();
    if (audit_requested) initialize_recording();
    sk2::determinism::prepare_input_audit(rdram);
}

extern "C" void sk2_frame_step_complete(uint8_t* rdram, recomp_context*) {
    if (!ultramodern::frame_step::enabled()) return;
    ultramodern::frame_step::frame_complete();
    // EOF remains terminal without requiring another permit or a partial
    // extra update. Finish real readers/guest bookkeeping before normal quit.
    const auto tick = MEM_HU(0, static_cast<gpr>(static_cast<std::int32_t>(0x8009ADE0)));
    if (sk2::input::replaying() && sk2::input::tick_status(tick) == sk2::input::Status::finished)
        ultramodern::frame_step::finish_after_drain();
}

// us.toml hook ahead of a blocking osRecvMesg/osSendMesg jal (or the processControllerInputs call), SK2_SITE_AUDIT_LOG
// only: the runtime stamps the call site into the calling guest's own park record. ctx and RDRAM are never modified.
extern "C" void sk2_site_audit_stamp(uint8_t* rdram, recomp_context*, unsigned site, unsigned deep) {
    ultramodern::frame_step::site_audit_stamp(rdram, site, deep != 0);
}

extern "C" void recomp_determinism_enabled(uint8_t*, recomp_context* ctx) {
    // First call is on the game thread, after the runtime has loaded the enabled mods.
    static const bool initialized = [] {
        if (!audit_requested) initialize_recording();
        return true;
    }();
    (void)initialized;
    ctx->r2 = sk2::determinism::enabled() ? 1 : 0;
}

extern "C" void recomp_determinism_rounding_mode(uint8_t*, recomp_context* ctx) {
    ctx->r2 = get_cop1_cs();
}

extern "C" void recomp_determinism_tick(uint8_t* rdram, recomp_context* ctx) {
    if (!sk2::determinism::enabled()) return;
    static sk2::determinism::Sample sample;
    const uint32_t address = static_cast<uint32_t>(ctx->r4);
    // patches.ld confines diagnostic data to the first 16 MiB of guest RAM.
    constexpr uint32_t guest_end = 0x81000000;
    auto invalid_packet = [&] {
        sample.error = 5;
        sk2::determinism::record(sample);
    };
    if ((address & 3) != 0 || address < 0x80000000 ||
        address > guest_end - SK2_DET_PACKET_HEADER_WORDS * sizeof(uint32_t)) {
        invalid_packet();
        return;
    }
    const gpr guest = static_cast<gpr>(static_cast<int64_t>(static_cast<int32_t>(address)));
    sample.global_tick = static_cast<uint32_t>(MEM_W(0, guest));
    sample.absolute_frame = sk2::determinism::audit_frame();
    sample.race_active = static_cast<uint32_t>(MEM_W(4, guest));
    sample.racer_count = static_cast<uint32_t>(MEM_W(8, guest));
    sample.projectile_count = static_cast<uint32_t>(MEM_W(12, guest));
    sample.error = static_cast<uint32_t>(MEM_W(16, guest));
    if (sample.error != 0 || sample.race_active == 0) {
        sk2::determinism::record(sample);
        return;
    }
    if (sample.race_active != 1 || sample.racer_count == 0 || sample.racer_count > SK2_DET_MAX_RACERS ||
        sample.projectile_count > SK2_DET_MAX_PROJECTILES) {
        invalid_packet();
        return;
    }
    const size_t count = SK2_DET_RACE_WORDS + sample.racer_count * SK2_DET_PLAYER_WORDS +
                         sample.projectile_count * SK2_DET_PROJECTILE_WORDS;
    if (address > guest_end - (SK2_DET_PACKET_HEADER_WORDS + count) * sizeof(uint32_t)) {
        invalid_packet();
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        sample.values[i] = static_cast<uint32_t>(MEM_W((SK2_DET_PACKET_HEADER_WORDS + i) * 4, guest));
    }
    sk2::determinism::record(sample);
}
