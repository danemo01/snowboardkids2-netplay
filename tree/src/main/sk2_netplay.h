#pragma once

// The netplay lobby of the frontend: a "Netplay" screen where one player hosts and the others join by the host's address,
// and the start of a rollback session from it (sk2_net_lobby.hpp, sk2_rollback.hpp).
//
// Netplay mode. Frame stepping and checkpointing are decided when the program starts, so a program that may start a
// session is started for it: `--netplay` on the command line, or SK2_NETPLAY=1. prepare_process() then creates the run
// folder (netplay-runs/run-<time>/ in the app folder: status.json, session.tape, session.log, ...) and sets the
// environment such a session needs before anything reads it. The launcher's Netplay entry restarts the program in this
// mode once (restart()); Back restarts it in the normal mode.

#include <filesystem>
#include <string>

struct SDL_Window;

namespace sk2::netplay {

// main(), after the program id is known and before sk2::frame_step::start(). False with `error`: the program must not go on.
bool prepare_process(int argc, char** argv, std::string& error);
bool active() noexcept;                              // this program runs in netplay mode
const std::filesystem::path& run_folder() noexcept;  // of this run (netplay mode)

// The game the lobby starts, as the launcher starts it.
void set_game(const std::u8string& game_id, const std::string& mod_game_id);

// The launcher's entries (the UI thread; carried out by update()). Netplay: the Netplay screen (netplay mode), or a restart
// into netplay mode. Single player (netplay mode only): a restart into the normal mode.
void open_from_launcher();
void single_player_from_launcher();
// The launcher's update callback (the UI thread), every time: from the first one on the UI exists.
void launcher_shown() noexcept;
// The launcher (the UI thread): a valid ROM is stored (found at the start, or just accepted by "Select ROM"). In netplay
// mode the Netplay screen does not open, and no lobby can be entered, before that.
void set_rom_ready(bool ready) noexcept;
// Main thread, once per frontend update: the lobby, the screen, the automation, what the UI thread asked for.
void update();

// Main thread. Starts this program again, in netplay mode or not, keeping the window where it is. On success the function
// does not return on POSIX (the program is replaced); on Windows the new program waits for this one to end, which is asked
// for here. False with `error`: nothing changed, the caller goes on.
bool restart(bool netplay, std::string& error);
// main(), first thing: `--wait-pid N` (set by restart() on Windows) waits for that process to end.
void wait_for_parent(int argc, char** argv);
// create_window(): puts a restarted program's window where the previous one was.
void restore_window(SDL_Window* window);

} // namespace sk2::netplay
