#include "sk2_determinism.hpp"
#include "sk2_determinism_hooks.h"

#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace det = sk2::determinism;
namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
gpr address(std::uint32_t value) {
    return static_cast<gpr>(static_cast<std::int64_t>(static_cast<std::int32_t>(value)));
}
void word(std::uint8_t* rdram, std::uint32_t at, std::uint32_t value) {
    MEM_W(0, address(at)) = static_cast<std::int32_t>(value);
}
void byte(std::uint8_t* rdram, std::uint32_t at, std::uint32_t value) {
    MEM_B(0, address(at)) = static_cast<std::int8_t>(value);
}
std::string load(const std::filesystem::path& path) {
    std::ifstream file(path);
    require(file.good(), "cannot read observer recording");
    return {std::istreambuf_iterator<char>(file), {}};
}
void includes(const std::string& line, const char* text) {
    require(line.find(text) != std::string::npos, text);
}
} // namespace

int main() {
    const auto path = std::filesystem::temp_directory_path() /
        ("sk2-observer-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".ndjson");
    try {
        std::vector<std::uint8_t> memory(0x1000000);
        auto* rdram = memory.data();
        constexpr std::uint32_t packet = 0x80000100, globals = 0x80000200;
        constexpr std::uint32_t scheduler = 0x80000300, task = 0x80000400;
        constexpr std::uint32_t header = 0x80000500, buffer = header + 0x20;
        constexpr std::uint32_t flag = 0x80000601;
        for (unsigned i = 0; i < SK2_DET_EVENT_CONTEXT_WORDS; ++i) word(rdram, packet + i * 4, globals + i * 4);
        word(rdram, packet, globals + 2);
        word(rdram, globals, 0xa55a0000 | 416); // u16 tick beside unrelated nonzero data.
        word(rdram, globals + 4, 300); // submitted render frame
        word(rdram, globals + 8, 298); // completed render frame
        word(rdram, globals + 12, 110);
        word(rdram, globals + 16, 23);
        word(rdram, globals + 20, scheduler);
        word(rdram, globals + 24, task);
        word(rdram, globals + 28, header);
        byte(rdram, scheduler + 0x18, 1);
        byte(rdram, task + 0x0e, 1);
        word(rdram, task + 0x20, 0x8004a634);
        word(rdram, task + 0x1c, buffer);
        word(rdram, task + 0x28, buffer);
        word(rdram, header + 8, 0x003a0000);
        word(rdram, header + 0x0c, 3);
        word(rdram, header + 0x14, 1);
        word(rdram, header + 0x18, 299);
        word(rdram, header + 0x1c, 17);
        recomp_context ctx{};
        ctx.r4 = address(packet);
        det::Metadata info;
        info.events = true;
        require(det::start(path, info), "observer recorder failed to start");
        const auto before_bind = ctx;
        const auto original_memory = memory;
        recomp_determinism_bind(rdram, &ctx);
        require(std::memcmp(&ctx, &before_bind, sizeof(ctx)) == 0, "bind changed guest registers");
        require(memory == original_memory, "bind changed guest memory");

        auto hook = [&](unsigned kind, unsigned subject, unsigned value) {
            const auto before = ctx;
            sk2_determinism_hook(rdram, &ctx, kind, subject, value);
            require(std::memcmp(&ctx, &before, sizeof(ctx)) == 0, "observer changed guest registers");
            require(memory == original_memory, "observer changed guest memory");
        };
        hook(SK2_DET_EVENT_task_state, task, 3);
        hook(SK2_DET_EVENT_task_callback, 0, 0x8004a700);
        hook(SK2_DET_EVENT_task_dispatch, task, 0);
        // A DMA worker must not be attributed to the suspended main task.
        hook(SK2_DET_EVENT_dma_unlock, buffer, 0);
        hook(SK2_DET_EVENT_cache_evict, buffer, 0);
        hook(SK2_DET_EVENT_cache_release, buffer, 0);
        hook(SK2_DET_EVENT_task_create, task, 0);
        hook(SK2_DET_EVENT_task_cleanup, task, 0);

        // An allocator miss overwrites a2; the observer must retain the original
        // flag pointer and must not log an uninitialized sequence word.
        ctx.r4 = 0x003a0000;
        ctx.r6 = address(flag);
        hook(100, 0, 0);
        ctx.r6 = 0;
        ctx.r2 = address(buffer);
        hook(101, 0, 0);
        // Emulate the actual hit flag from a subsequent cached allocation.
        byte(rdram, flag, 1);
        const auto hit_memory = memory;
        ctx.r6 = address(flag);
        const auto hit_context = ctx;
        sk2_determinism_hook(rdram, &ctx, 100, 0, 0);
        sk2_determinism_hook(rdram, &ctx, 101, 0, 0);
        require(std::memcmp(&ctx, &hit_context, sizeof(ctx)) == 0 && memory == hit_memory,
                "cache-hit observer changed the game");
        det::Sample sample;
        sample.race_active = 1;
        sample.racer_count = 1;
        det::record(sample);
        det::stop();
        require(det::complete(), "observer trace did not finalize");
        const auto text = load(path);
        includes(text, "\"kind\":\"cache_snapshot\"");
        includes(text, "\"old_state\":1,\"new_state\":3");
        includes(text, "\"kind\":\"task_dispatch\"");
        includes(text, "\"kind\":\"dma_unlock\"");
        const auto dma = text.substr(text.find("\"kind\":\"dma_unlock\""));
        const auto dma_line = dma.substr(0, dma.find('\n'));
        includes(dma_line, "\"scheduler\":0,\"scheduler_state\":0,\"task\":0");
        includes(dma_line, "\"global_tick\":416,\"frame\":300,\"completed_frame\":298");
        includes(dma_line, "\"locked\":1");
        includes(dma_line, "\"old_state\":1,\"new_state\":0");
        const auto miss = text.substr(text.find("\"kind\":\"cache_miss\""));
        includes(miss.substr(0, miss.find('\n')), "\"dma_sequence\":0");
        const auto hit = text.substr(text.find("\"kind\":\"cache_hit\""));
        includes(hit.substr(0, hit.find('\n')), "\"dma_sequence\":17");
        includes(text, "\"events\":11");

        // Corrupt input must invalidate the recording, not read outside RAM.
        std::filesystem::remove(path);
        require(det::start(path, info), "observer restart failed");
        ctx.r4 = address(packet);
        recomp_determinism_bind(rdram, &ctx);
        det::record(sample);
        sk2_determinism_hook(rdram, &ctx, SK2_DET_EVENT_task_state, 0xfffffffc, 3);
        det::stop();
        require(!det::complete(), "invalid task pointer advertised completeness");
        require(load(path).find("\"complete\":true") == std::string::npos,
                "malformed guest event left a successful footer");
        std::filesystem::remove(path);
        std::cout << "determinism observer tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        det::stop();
        std::filesystem::remove(path);
        std::cerr << error.what() << '\n';
        return 1;
    }
}
