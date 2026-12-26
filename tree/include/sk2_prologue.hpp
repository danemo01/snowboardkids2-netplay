#pragma once

// A session prologue: the first P frames of a session, known in full to every machine before it starts, so that they are
// run locally (unpaced, hidden, without the network) and the players meet at frame P. The script is data, not policy: the
// session (src/game/rollback_session.cpp) only asks for the frames of an id.
//
// "battle:N" (N = 2, 3, 4) is the way from power-on to the Battle "Character Select" board with N players, as it was found
// frame by frame for the authored battle tapes (multiplayer bring-up, route table): 3-frame presses on pad 0 and nothing on
// the other pads. It is exactly the first P frames of those tapes, frame-level fields included: the tapes carry "stale"
// (not fresh) controller reads at frame 0 and at the odd frames 425..441, inherited from the recording the route was found
// on, and the guest ignores the pads of a stale frame (the A press at 425..427 is seen at 426 only). The pattern is kept so
// that the state at frame P equals a replay of the tape's first P frames bit for bit. The zero save is assumed (the
// save-slot screen shows three empty files).
//
// P is 64 frames after the last press ("Starting new game. OK?"): the board is up, and it is before the tapes' first press
// on the board (778 / 816 / 828), so from P on every player chooses with their own pad.
//
// "battle+:N" is the same way with EVERYTHING UNLOCKED: all Battle courses and all boards (and the two extra characters).
// Nothing is patched and no save is involved: it enters the game's own code on the title menu, with pad 0, as a player can
// (lib/sk2-decomp src/ui/title_screen.c, checkUnlockAllCheatCode -> unlockAllContent): Z, B, C-Up, D-Down, stick Left, stick
// Right, D-Up, R, Z, A. Battle mode works on the save in memory, which the title screen resets to a fresh one every time it
// comes up and which "Starting new game" on the save-file screen keeps; the code changes that save in memory, and the route
// goes on from the same title screen, so nothing resets it afterwards. Where: battle:N's A at 364..366 opens START's
// submenu (STORY / BATTLE). 50 neutral frames are inserted at frame 367 and the code is entered in them, a 3-frame press
// every 5 frames from 369: its B leaves the submenu, its D-Down and D-Up move the main menu's cursor to TRAINING and back,
// its last A (414..416) opens the submenu again and is what unlocks. Every later frame of battle:N, its flags included, comes
// 50 frames later; P is 50 more (814 / 833 / 845).
//
// "frames:P" (tests) has no script: the first P frames of the session's own tape source are the prologue.

#include "sk2_input.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace sk2::prologue {

constexpr std::uint16_t button_a = 0x8000, button_b = 0x4000, button_z = 0x2000, button_start = 0x1000, dpad_up = 0x0800, dpad_down = 0x0400,
                        dpad_right = 0x0100, button_r = 0x0010, c_up = 0x0008;
constexpr unsigned press_frames = 3;
// battle+:N: where the unlock code goes, and the code (buttons, or the stick's x when the step is a stick direction).
constexpr std::size_t unlock_insert_at = 367, unlock_inserted = 50, unlock_first_press = 369, unlock_press_every = 5;
struct CodeStep { std::uint16_t button; std::int8_t x; };
constexpr CodeStep unlock_code[] = {{button_z, 0}, {button_b, 0}, {c_up, 0}, {dpad_down, 0}, {0, -80}, {0, 80}, {dpad_up, 0}, {button_r, 0}, {button_z, 0}, {button_a, 0}};

struct Press { std::uint16_t at; std::uint16_t button; };

// Pad 0's presses up to the board, per player count.
constexpr Press battle_2[] = {{301, button_start}, {364, button_a}, {407, dpad_down}, {425, button_a}, {528, dpad_right},
                              {546, button_a}, {579, button_a}, {642, button_a}, {700, button_a}};
constexpr Press battle_3[] = {{301, button_start}, {364, button_a}, {407, dpad_down}, {425, button_a}, {528, dpad_right}, {540, dpad_right},
                              {558, button_a}, {598, button_a}, {661, button_a}, {719, button_a}};
constexpr Press battle_4[] = {{301, button_start}, {364, button_a}, {407, dpad_down}, {425, button_a}, {528, dpad_right}, {540, dpad_right},
                              {552, dpad_right}, {570, button_a}, {610, button_a}, {673, button_a}, {731, button_a}};
constexpr std::uint64_t settle_frames = 64; // from the last press to P

constexpr bool stale(std::uint64_t frame) noexcept { return frame == 0 || (frame >= 425 && frame <= 441 && frame % 2 == 1); }

// "battle:2".."battle:4" and "battle+:2".."battle+:4" -> the player count; "frames:P" -> P in `frames` and players 0.
// False: not a prologue id.
inline bool unlocked(const std::string& id) { return id.size() == 9 && id.compare(0, 8, "battle+:") == 0 && id[8] >= '2' && id[8] <= '4'; }
inline bool parse(const std::string& id, unsigned& players, std::uint64_t& frames) {
    players = 0;
    frames = 0;
    if (id.size() == 8 && id.compare(0, 7, "battle:") == 0 && id[7] >= '2' && id[7] <= '4') {
        players = static_cast<unsigned>(id[7] - '0');
        return true;
    }
    if (unlocked(id)) {
        players = static_cast<unsigned>(id[8] - '0');
        return true;
    }
    if (id.size() > 7 && id.size() <= 13 && id.compare(0, 7, "frames:") == 0) {
        for (std::size_t at = 7; at < id.size(); ++at) {
            if (id[at] < '0' || id[at] > '9') return false;
            frames = frames * 10 + static_cast<std::uint64_t>(id[at] - '0');
        }
        return frames > 0;
    }
    return false;
}

// The script of "battle:players" (2..4), or of "battle+:players" with `everything_unlocked`; empty for any other count.
inline std::vector<input::Frame> battle(unsigned players, bool everything_unlocked = false) {
    const Press* presses = players == 2 ? battle_2 : players == 3 ? battle_3 : players == 4 ? battle_4 : nullptr;
    const std::size_t count = players == 2 ? std::size(battle_2) : players == 3 ? std::size(battle_3) : players == 4 ? std::size(battle_4) : 0;
    if (presses == nullptr) return {};
    std::vector<input::Frame> frames(presses[count - 1].at + settle_frames);
    for (std::uint64_t index = 0; index < frames.size(); ++index) {
        auto& frame = frames[static_cast<std::size_t>(index)];
        frame.fresh = !stale(index);
        frame.present_mask = 0x0F;
        frame.connected_mask = 0x0F;
    }
    for (std::size_t press = 0; press < count; ++press)
        for (unsigned held = 0; held < press_frames; ++held) frames[presses[press].at + held].pads[0].buttons = presses[press].button;
    if (everything_unlocked) {
        input::Frame neutral;
        neutral.fresh = true;
        neutral.present_mask = 0x0F;
        neutral.connected_mask = 0x0F;
        frames.insert(frames.begin() + static_cast<std::ptrdiff_t>(unlock_insert_at), unlock_inserted, neutral);
        for (std::size_t step = 0; step < std::size(unlock_code); ++step)
            for (unsigned held = 0; held < press_frames; ++held) {
                auto& pad = frames[unlock_first_press + step * unlock_press_every + held].pads[0];
                pad.buttons = unlock_code[step].button;
                pad.x = unlock_code[step].x;
            }
    }
    return frames;
}
// The script of a prologue id; empty when the id has none ("frames:P") or is not one.
inline std::vector<input::Frame> script(const std::string& id) {
    unsigned players = 0;
    std::uint64_t frames = 0;
    if (!parse(id, players, frames) || players == 0) return {};
    return battle(players, unlocked(id));
}

inline bool same(const input::Frame& a, const input::Frame& b) noexcept {
    if (a.fresh != b.fresh || a.present_mask != b.present_mask || a.connected_mask != b.connected_mask) return false;
    for (unsigned pad = 0; pad < 4; ++pad)
        if (a.pads[pad].buttons != b.pads[pad].buttons || a.pads[pad].x != b.pads[pad].x || a.pads[pad].y != b.pads[pad].y ||
            a.pads[pad].error != b.pads[pad].error) return false;
    return true;
}

} // namespace sk2::prologue
