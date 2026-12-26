#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include <cassert>
#include "ultramodern/frame_step.hpp"
#include "ultramodern/checkpoint.hpp"
#include "ultramodern/audio_trace.hpp"
#include "ultramodern/logical_audio.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <limits>
#include <mutex>

static uint32_t sample_rate = 48000;

static ultramodern::audio_callbacks_t audio_callbacks;

namespace {
// The guest-visible queue of frame-step mode (ultramodern/logical_audio.hpp: signed, carries a deficit down to one VI).
ultramodern::logical_audio::Queue logical_queue;
void update_logical_audio(std::uint32_t rate) {
    ultramodern::logical_audio::advance(logical_queue, ultramodern::frame_step::ticks(), rate);
}

// Audio trace (ultramodern/audio_trace.hpp): what the game queued, frame by frame, heard or not.
std::mutex trace_mutex;
std::ofstream trace_file;
std::atomic<bool> trace_on{false};
void trace_buffer(const std::uint8_t* data, std::uint32_t byte_count, bool muted) {
    std::uint64_t hash = 1469598103934665603ull; // FNV-1a
    for (std::uint32_t index = 0; index < byte_count; ++index) hash = (hash ^ data[index]) * 1099511628211ull;
    const auto counters = ultramodern::frame_step::counters_get();
    const auto mark = ultramodern::frame_step::restore_mark();
    char line[256];
    const int length = std::snprintf(line, sizeof line,
        "{\"pass\":%llu,\"from\":%llu,\"completed\":%llu,\"vis\":%llu,\"rate\":%u,\"bytes\":%u,\"fnv\":\"%016llx\",\"muted\":%s}\n",
        static_cast<unsigned long long>(mark.count), static_cast<unsigned long long>(mark.completed),
        static_cast<unsigned long long>(counters.completed), static_cast<unsigned long long>(counters.logical_vis),
        static_cast<unsigned>(sample_rate), static_cast<unsigned>(byte_count), static_cast<unsigned long long>(hash), muted ? "true" : "false");
    std::lock_guard lock(trace_mutex);
    if (trace_file.is_open() && length > 0) {
        trace_file.write(line, length);
        trace_file.flush(); // a run that is killed keeps every complete line
    }
}
}

bool ultramodern::audio_trace::open(const std::filesystem::path& path, std::string& error) {
    std::lock_guard lock(trace_mutex);
    std::error_code ignored;
    if (trace_file.is_open()) {
        error = "the audio trace is already open"; // the running trace goes on
        return false;
    }
    if (std::filesystem::exists(path, ignored)) {
        error = "the audio trace file exists already: " + path.string();
        return false;
    }
    trace_file.open(path, std::ios::out | std::ios::binary);
    if (trace_file) trace_file << "{\"format\":\"sk2-audio-trace\",\"version\":1}\n" << std::flush;
    if (!trace_file) {
        trace_file.close();
        trace_file.clear();
        error = "cannot write the audio trace file: " + path.string();
        return false;
    }
    trace_on.store(true, std::memory_order_release);
    return true;
}
void ultramodern::audio_trace::close() noexcept {
    std::lock_guard lock(trace_mutex);
    trace_on.store(false, std::memory_order_release);
    if (trace_file.is_open()) trace_file.close();
}
bool ultramodern::audio_trace::enabled() noexcept { return trace_on.load(std::memory_order_acquire); }

// Checkpoint domain (class R): the logical audio queue accounting that osAiGetLength derives from in step mode. The
// host device queue is not guest-visible and is not captured.
static bool audio_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) {
    ultramodern::checkpoint::BlobWriter writer(blob);
    ultramodern::logical_audio::save(writer, sample_rate, logical_queue);
    return true;
}
static void audio_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    ultramodern::checkpoint::BlobReader reader(blob);
    uint32_t rate = 0;
    ultramodern::logical_audio::Queue queue;
    if (ultramodern::logical_audio::restore(reader, rate, queue)) {
        sample_rate = rate;
        logical_queue = queue;
    }
}
void ultramodern::checkpoint::register_audio_domain() { register_domain({"audio", audio_save, audio_restore, nullptr}); }

void ultramodern::set_audio_callbacks(const ultramodern::audio_callbacks_t& callbacks) {
    audio_callbacks = callbacks;
}

void ultramodern::init_audio() {
    // Pick an initial dummy sample rate; this will be set by the game later to the true sample rate.
    set_audio_frequency(48000);
}

void ultramodern::set_audio_frequency(uint32_t freq) {
    if (frame_step::enabled()) update_logical_audio(sample_rate);
    if (audio_callbacks.set_frequency) {
        audio_callbacks.set_frequency(freq);
    }
    sample_rate = freq;
}

void ultramodern::queue_audio_buffer(RDRAM_ARG PTR(int16_t) audio_data_, uint32_t byte_count) {
    // Ensure that the byte count is an integer multiple of samples.
    assert((byte_count & 1) == 0);
    if (frame_step::enabled()) {
        update_logical_audio(sample_rate);
        ultramodern::logical_audio::append(logical_queue, byte_count);
        if (logical_queue.level > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) frame_step::fail("logical audio queue overflow");
    }

    // Calculate the number of samples from the number of bytes.
    uint32_t sample_count = byte_count / sizeof(int16_t);

    // Queue the swapped audio data. A muted frame's samples are not queued to the host device; the logical accounting
    // above (what osAiGetLength reports) and the RSP audio task that produced the samples are unchanged.
    bool muted = false;
    if (sample_count > 0 && audio_callbacks.queue_samples) {
        muted = frame_step::hidden::mute_audio();
        if (!muted) audio_callbacks.queue_samples(TO_PTR(int16_t, audio_data_), sample_count);
    }
    else {
        muted = frame_step::hidden::muted(); // no device or nothing to queue: only the trace wants to know
    }
    if (sample_count > 0 && trace_on.load(std::memory_order_relaxed)) {
        trace_buffer(TO_PTR(std::uint8_t, audio_data_), byte_count, muted);
    }
}

// For SDL2
//uint32_t buffer_offset_frames = 1;
// For Godot
float buffer_offset_frames = 0.5f;

// If there's ever any audio popping, check here first. Some games are very sensitive to
// the remaining sample count and reporting a number that's too high here can lead to issues.
// Reporting a number that's too low can lead to audio lag in some games.
uint32_t ultramodern::get_remaining_audio_bytes() {
    // Get the number of remaining buffered audio bytes.
    uint32_t buffered_byte_count;
    if (frame_step::enabled()) {
        update_logical_audio(sample_rate);
        buffered_byte_count = static_cast<std::uint32_t>(ultramodern::logical_audio::length(logical_queue));
    }
    else if (audio_callbacks.get_frames_remaining != nullptr) {
        buffered_byte_count = audio_callbacks.get_frames_remaining() * 2 * sizeof(int16_t);
    }
    else {
        buffered_byte_count = 100;
    }
    // Adjust the reported count to be some number of refreshes in the future, which helps ensure that
    // there are enough samples even if the audio thread experiences a small amount of lag. This prevents
    // audio popping on games that use the buffered audio byte count to determine how many samples
    // to generate.
    uint32_t samples_per_vi = (sample_rate / 60);
    if (buffered_byte_count > static_cast<uint32_t>(buffer_offset_frames * sizeof(int16_t) * samples_per_vi)) {
        buffered_byte_count -= static_cast<uint32_t>(buffer_offset_frames * sizeof(int16_t) * samples_per_vi);
    }
    else {
        buffered_byte_count = 0;
    }
    return buffered_byte_count;
}
