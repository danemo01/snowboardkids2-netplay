#include "sk2_view_audio.hpp"
#include "sk2_view.hpp"
#include "librecomp/rsp.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <vector>

extern RspUcodeFunc aspMain;
std::uint8_t dmem[0x1000];
std::uint16_t rspReciprocals[512], rspInverseSquareRoots[512];

namespace {
void check(bool ok, const char* what) {
    if (!ok) { std::cerr << what << '\n'; std::exit(1); }
}
constexpr unsigned k = 0x80000000, players = 0x100000, mgr = 0x110000, task = 0x120000;
constexpr unsigned commands = task + 0x100, output = task + 0x4000, frames = 160;
std::vector<std::uint8_t> ram(0x180000);
void word(unsigned p, unsigned value) { std::memcpy(ram.data() + p, &value, 4); }
void half(unsigned p, std::uint16_t value) { std::memcpy(ram.data() + (p ^ 2), &value, 2); }
void byte(unsigned p, unsigned value) { ram[p ^ 3] = value; }
void route(int port) { sk2::view::Report r; r.port = port; sk2::view::report(r); }

void race() {
    word(0xAFE8C, k + 0xD0000); byte(0xD0004, 1); byte(0xD0008, 4);
    word(0xA2D80, 0x8003F368); byte(0xA2D88, 1); word(0xA2D98, k + 0xE0000);
    word(0xA2DA0, k + 0xD1000); half(0xA2DB8, 1);
    byte(0xD100E, 1); word(0xD1020, 0x800B7B7C);
    word(0xE0010, k + players); byte(0xE007A, 8);
    for (int i = 0; i < 3; ++i) byte(0xE005D + i, 4);
    word(0xA2990, k + mgr); word(0xA64D8, k + task); word(0xA64E0, 0x37A20);
    word(0xA64E8, 24); word(0xA64EC, k + 0x130000); word(0xA64F0, k + 0x131000);
    word(mgr + 0x24, 100); half(mgr + 0x64, 1); // P1 board
    word(mgr + 0x24 + 5 * 4, 101); half(mgr + 0x64 + 5 * 2, 70); // P2 voice
    sk2_audio_position(ram.data(), k + players + 2 * 0xBE8 + 0x434, 7, 0);
    word(0xD2000, 102); sk2_audio_spatial(ram.data(), 0, k + 0xD2000); // P3 impact
    word(0xD2000, 103); word(0xA2D1C, 0x11C);
    sk2_audio_announcement(ram.data(), k + 0xD2000, k + players + 3 * 0xBE8, 0); // P4 trick
    word(0xD2000, 104); word(0xA2D1C, 0x119);
    sk2_audio_announcement(ram.data(), k + 0xD2000, 0, 2); // P3 placement
    sk2_audio_position(ram.data(), k + 0xD4000, 9, k + players);
    word(0xD2000, 105); sk2_audio_spatial(ram.data(), 0, k + 0xD2000); // P1 item
}

// Each voice has a disjoint pulse. Test the real stereo samples, not just a list of muted slots.
void sequence() {
    unsigned at = commands;
    auto emit = [&](unsigned a, unsigned b) { word(at, a); word(at + 4, b); at += 8; };
    emit(0x02000440, 4 * frames * 2); // clear main and aux
    for (unsigned i = 0; i < 9; ++i) {
        const unsigned pv = 0x134000 + i * 0x100, env = 0x136000 + i * 0x100;
        word(0x130008 + i * 0x1C, k + pv); word(pv + 0xA0, k + env);
        // P2 child voice; music with the same numeric handle; unowned course effect.
        word(0x131044 + i * 0x134, i == 6 || i == 7 ? 101 : 100 + i);
        half(0x1310A2 + i * 0x134, i == 7 ? 0 : 1);
        const unsigned source = task + 0x5000 + i * 0x200;
        for (unsigned n = 0; n < 16; ++n) half(source + 2 * (i * 16 + n), 8000);
        emit(0x08000000, frames * 2); emit(0x04000000, source);
        emit(0x08000000, 0x04400000 | (frames * 2)); emit(0x08080580, 0x06C00800);
        emit(0x09064000, 0); emit(0x09044000, 0);
        emit(0x09024000, 0x10000); emit(0x09004000, 0x10000); emit(0x09087FFF, 0);
        emit(0x03090000, env);
    }
    emit(0x08000000, frames * 2); emit(0x0D000000, 0x04400580);
    emit(0x08000000, frames * 4); emit(0x06000000, output);
    word(task + 0x30, k + commands); word(task + 0x34, at - commands);
}
} // namespace

int main() {
    std::ifstream rom(SK2_AUDIO_ROM, std::ios::binary);
    std::array<std::uint8_t, 0x1000> initial{};
    rom.seekg(0x9DE70); // aspMainDataStart in the US main segment
    check(bool(rom.read(reinterpret_cast<char*>(initial.data()), 0xF80)), "US ROM audio data required");
    for (unsigned i = 0; i < 0xF80; i += 4) std::reverse(initial.begin() + i, initial.begin() + i + 4);
    sk2::view::detail::settings.mode = sk2::view::Mode::own;
    route(0); race(); sequence();
    std::memcpy(initial.data() + 0xFC0, ram.data() + task, 0x40);
    std::memcpy(dmem, initial.data(), initial.size());
    auto reference = ram;
    check(aspMain(reference.data(), 0) == RspExitReason::Broke, "original audio task failed");
    std::array<std::uint8_t, 4096> final{};
    std::memcpy(final.data(), dmem, final.size());
    auto* pcm = reinterpret_cast<std::int16_t*>(ram.data() + output);
    const auto before = ram;
    auto run = [&](int port, bool isolated) {
        std::copy(before.begin(), before.end(), ram.begin());
        std::memcpy(dmem, initial.data(), initial.size());
        route(port);
        sk2_audio_prepare(ram.data(), k + task);
        check(sk2::view_audio::mix(ram.data(), 0) == RspExitReason::Broke, "mix failed");
        check(ram == reference && !std::memcmp(dmem, final.data(), final.size()), "guest RAM or DMEM diverged");
        auto* heard = sk2::view_audio::samples(pcm, frames * 2);
        check((heard != pcm) == isolated, "wrong AI buffer selected");
        constexpr int owner[] = {0, 1, 2, 3, 2, 0, 1, -1, -1};
        for (unsigned i = 0; i < 9; ++i) {
            unsigned index = i * 32 + 10;
            check(pcm[index] > 3000, "missing reference pulse");
            const auto expected = !isolated || owner[i] < 0 || owner[i] == port ? pcm[index] : 0;
            if (heard[index] != expected) std::cerr << "port " << port << " voice " << i << " actual " << heard[index] << " expected " << expected << '\n';
            check(heard[index] == expected, "rider or shared mix incorrect");
        }
    };
    run(0, true);
    sk2::view_audio::checkpoint(10, false);
    for (int port = 1; port < 4; ++port) run(port, true);
    route(0); sk2::view_audio::checkpoint(10, true);
    auto* restored = sk2::view_audio::samples(pcm, frames * 2);
    check(restored[10] == pcm[10] && !restored[42] && !restored[106], "future mix survived rollback");
    check(sk2::view_audio::samples(pcm + 2, frames * 2) == pcm + 2 &&
          sk2::view_audio::samples(pcm, frames) == pcm, "substituted unrelated AI output");
    run(-1, false);
    sk2::view::detail::settings.mode = sk2::view::Mode::split;
    run(1, false);
    std::cout << "PASS: real RSP, four rider mixes, shared audio, rollback and split; identical guest RAM and DMEM\n";
}
