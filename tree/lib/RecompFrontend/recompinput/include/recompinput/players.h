#ifndef __RECOMP_INPUT_PLAYER_ASSIGNMENT_H__
#define __RECOMP_INPUT_PLAYER_ASSIGNMENT_H__

#include "recompinput.h"

namespace recompinput {
struct Player {
    SDL_GameController* controller = nullptr;
    // What a controller is, remembered from the moment it was assigned: the GUID tuple (vendor, product, version, crc16) and the serial
    // (profiles::get_string_from_controller_guid). A re-plugged controller with this identity takes the slot back. Empty for the keyboard.
    std::string identity;
    bool keyboard_enabled = false;
    std::chrono::high_resolution_clock::duration last_button_press_timestamp =
        std::chrono::high_resolution_clock::duration::zero();

    Player()
        : controller(nullptr), keyboard_enabled(false),
          last_button_press_timestamp(std::chrono::high_resolution_clock::duration::zero()) {};

    void button_pressed();
};

namespace players {
size_t get_number_of_assigned_players();
size_t get_max_number_of_players();
size_t get_configured_max_number_of_players();
size_t get_assignment_max_number_of_players();
bool is_single_player_mode();
void set_single_player_mode(bool single_player);
void request_game_player_count(size_t player_count);
void apply_pending_game_player_count();
void set_min_number_of_players(size_t min_players);
void set_max_number_of_players(size_t max_players);
void set_player_count_range(size_t min_players, size_t max_players);
const Player& get_player(int player_index, bool temp_player = false);
bool get_player_is_assigned(int player_index, bool temp_player = false);
bool has_enough_players_assigned();
InputDevice get_player_input_device(int player_index, bool temp_player = false);
// A rollback session's view of a player slot. attached: its device is present now (the keyboard, and every slot in single-player mode, always are;
// a controller is when SDL still reports it attached). describe: the device in words, for the session's status.
bool player_is_attached(int player_index);
std::string describe_player(int player_index);
// A controller was just opened: when a player's controller has been unplugged and this one has the same identity, the lowest such player takes
// it over and true is returned (no modal). The caller must hold the controllers mutex, under which the input code dereferences player.controller
// (use recompinput::rebind_player_controller).
bool rebind_detached_controller(SDL_GameController* fresh);
} // namespace players

namespace playerassignment {
bool is_active();
bool is_game_assignment_active();
void start();
void stop();
void stop_and_close_modal();
void apply_player_assignment();
void commit_player_assignment();
void add_keyboard_player();
bool met_assignment_requirements();
bool is_player_currently_assigning(int player_index);
bool was_keyboard_assigned();
std::chrono::steady_clock::duration get_player_time_since_last_button_press(int player_index);

void process_sdl_event(SDL_Event* event);
} // namespace playerassignment
} // namespace recompinput

#endif // __RECOMP_INPUT_PLAYER_ASSIGNMENT_H__
