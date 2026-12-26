// The guest-visible audio queue of frame-step mode (ultramodern/logical_audio.hpp) against a model of the game's own buffer
// sizing. The queue is plain arithmetic, so the logical clock is a counter here and the "game" is the sizing rule of
// Snowboard Kids 2 (decomp src/audio/audio_manager.c, audioCreateAndScheduleTask) at its rate, 22050 Hz: once per VI it
// appends the previous buffer, reads osAiGetLength (ultramodern subtracts half a VI first) and asks for
// ((368 - length/4) + 240 + 16) & ~15 frames, at least 352. Nothing here touches the runtime, SDL or the game.
#include "ultramodern/checkpoint.hpp"
#include "ultramodern/logical_audio.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace la = ultramodern::logical_audio;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }

constexpr std::uint32_t rate = 22050;
constexpr std::uint64_t vi_ticks = 781250;                                    // one VI of the logical clock
constexpr std::uint64_t offset = static_cast<std::uint64_t>(0.5f * 2 * (rate / 60)); // audio.cpp: buffer_offset_frames 0.5
constexpr double drained_per_vi = rate / 60.0;                                // 367.5 frames

// The game: one audio task per VI.
struct Game {
    la::Queue queue;
    std::uint64_t now = 0;
    std::uint32_t previous = 0; // frames of the buffer the next task appends
    bool clamped = false;       // the rule before 38-logical-ai-deficit: the level never went below zero
    std::uint32_t task(bool produces = true) {
        now += vi_ticks;
        la::advance(queue, now, rate);
        if (clamped) queue.level = std::max<std::int64_t>(queue.level, 0);
        if (!produces) { previous = 0; return 0; }
        if (previous) la::append(queue, previous * la::bytes_per_frame);
        const auto length = la::length(queue);
        const auto reported = length > offset ? length - offset : 0;
        const auto current = static_cast<std::int64_t>(reported / 4);
        auto frames = static_cast<std::uint32_t>(((368 - current) + 240 + 16) & 0xFFF0);
        frames = std::max<std::uint32_t>(frames, 352);
        previous = frames;
        return frames;
    }
};

double mean(const std::vector<std::uint32_t>& sizes, std::size_t from, std::size_t to) {
    double sum = 0;
    for (std::size_t index = from; index < to; ++index) sum += sizes[index];
    return sum / static_cast<double>(to - from);
}

void test_lowest_level_and_drain() {
    require(la::lowest_level(22050) == -1470 && la::lowest_level(48000) == -3200 && la::lowest_level(32000) == -2133,
            "the lowest level is one VI of audio");
    la::Queue queue;
    la::append(queue, 10000);
    la::advance(queue, vi_ticks, rate);     // 367 frames drained, half a frame left in the fraction
    la::advance(queue, 2 * vi_ticks, rate); // 368: two VIs drain exactly 735 frames
    require(queue.level == 10000 - 735 * 4 && queue.fraction == 0, "two VIs drain 735 frames at 22050 Hz");
    la::advance(queue, 60 * vi_ticks, rate); // a second without audio: drained far beyond what was queued
    require(queue.level == la::lowest_level(rate) && la::length(queue) == 0, "the deficit stops at one VI");
    la::advance(queue, 6000 * vi_ticks, rate);
    require(queue.level == la::lowest_level(rate), "a long pause stays at the lowest level");
    la::append(queue, 1408);
    require(queue.level == 1408 - 1470 && la::length(queue) == 0, "a buffer smaller than the debt still reads as empty");
}

void test_the_game_produces_what_the_ai_drains() {
    Game carried, clamped;
    clamped.clamped = true;
    std::vector<std::uint32_t> with_carry, with_clamp;
    for (int vi = 0; vi < 3600; ++vi) { with_carry.push_back(carried.task()); with_clamp.push_back(clamped.task()); }
    // The defect this change removes: with the level clamped at zero the game asks for its minimum, 352, on every task.
    require(with_clamp[0] == 624 && std::all_of(with_clamp.begin() + 1, with_clamp.end(), [](auto f) { return f == 352; }) &&
            mean(with_clamp, 600, 3600) == 352.0, "the clamped queue no longer reproduces the old 352-frame sizing");
    const double steady = mean(with_carry, 600, 3600);
    require(steady > drained_per_vi - 0.05 && steady < drained_per_vi + 0.05,
            "carried, the game produces what the AI drains (mean " + std::to_string(steady) + " per VI)");
    require(std::all_of(with_carry.begin() + 600, with_carry.end(), [](auto f) { return f == 352 || f == 368; }),
            "carried, the game alternates its two sizes");
    std::int64_t lowest = 0;
    for (int vi = 0; vi < 600; ++vi) { carried.task(); lowest = std::min(lowest, carried.queue.level); }
    require(lowest > la::lowest_level(rate), "in steady play the floor is never reached");
    std::cout << "game sizing: clamped 352.0 frames per VI, carried " << steady << " (AI drains " << drained_per_vi << ")\n";
}

void test_a_pause_does_not_become_an_oversupply() {
    Game game;
    for (int vi = 0; vi < 600; ++vi) game.task();
    for (int vi = 0; vi < 600; ++vi) game.task(false); // ten seconds without audio (a load)
    require(game.queue.level == la::lowest_level(rate), "the pause left more than one VI of debt");
    std::vector<std::uint32_t> after;
    for (int vi = 0; vi < 100; ++vi) after.push_back(game.task());
    const double first = mean(after, 0, after.size());
    double excess = 0;
    for (auto frames : after) excess += frames - drained_per_vi;
    // The model (local://sk2-windows-hitch-analysis.md) predicts a mean of 370.9 over these 100 VIs: about one buffer of
    // catch-up. Without the floor the game would ask for 624 frames per VI for as long as the debt lasted.
    require(first < 371.0 && excess < drained_per_vi, "after a pause the catch-up exceeds one VI of audio (" + std::to_string(excess) + " frames)");
    require(std::all_of(after.begin() + 50, after.end(), [](auto f) { return f == 352 || f == 368; }), "the sizing did not settle after the pause");
    std::cout << "after a 10 s pause: mean " << first << " frames per VI over 100 VIs, catch-up " << excess << " frames\n";
}

void test_checkpoint_round_trip() {
    la::Queue queue;
    la::append(queue, 1408);
    la::advance(queue, vi_ticks, rate); // 1408 - 367 * 4 = -60: a carried deficit, and half a frame in the fraction
    require(queue.level == -60 && queue.fraction != 0, "setup: a negative level");
    std::vector<std::uint8_t> blob;
    ultramodern::checkpoint::BlobWriter writer(blob);
    la::save(writer, rate, queue);
    require(blob.size() == 4 + 8 + 8 + 8, "the domain layout changed size");
    std::int64_t stored = 0;
    std::memcpy(&stored, blob.data() + 4, sizeof stored);
    require(stored == -60, "the level is not stored as two's complement after the rate");
    std::uint32_t restored_rate = 0;
    la::Queue restored;
    ultramodern::checkpoint::BlobReader reader(blob);
    require(la::restore(reader, restored_rate, restored) && reader.done() && restored_rate == rate && restored == queue,
            "a negative level did not survive the round trip");
    for (int vi = 2; vi < 40; ++vi) { // both continue identically
        la::advance(queue, vi * vi_ticks, rate);
        la::advance(restored, vi * vi_ticks, rate);
        if (vi % 3 == 0) { la::append(queue, 1472); la::append(restored, 1472); }
        require(queue == restored && la::length(queue) == la::length(restored), "the restored queue diverged");
    }
    // A blob in the old layout (the level as an unsigned count) restores to the same level.
    std::vector<std::uint8_t> old_blob;
    ultramodern::checkpoint::BlobWriter old_writer(old_blob);
    old_writer.put(rate);
    old_writer.put(std::uint64_t{5000});
    old_writer.put(std::uint64_t{123 * vi_ticks});
    old_writer.put(std::uint64_t{7});
    la::Queue old_queue;
    ultramodern::checkpoint::BlobReader old_reader(old_blob);
    require(la::restore(old_reader, restored_rate, old_queue) && old_queue.level == 5000 && old_queue.ticks == 123 * vi_ticks &&
            old_queue.fraction == 7, "an unsigned level of the old layout restored differently");
    // A short blob leaves the queue alone.
    old_blob.resize(10);
    la::Queue untouched = queue;
    ultramodern::checkpoint::BlobReader short_reader(old_blob);
    require(!la::restore(short_reader, restored_rate, untouched) && untouched == queue, "a short blob changed the queue");
}

} // namespace

int main() {
    try {
        test_lowest_level_and_drain();
        test_the_game_produces_what_the_ai_drains();
        test_a_pause_does_not_become_an_oversupply();
        test_checkpoint_round_trip();
    } catch (const std::exception& error) {
        std::cerr << "logical audio test failed: " << error.what() << "\n";
        return 1;
    }
    std::cout << "logical audio tests passed\n";
    return 0;
}
