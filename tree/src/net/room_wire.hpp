#pragma once
// The room protocol's wire (include/sk2_net_room.hpp), shared by the games' side (room.cpp), the server (room_server.cpp)
// and their tests. Private to the library: nothing outside builds or reads these datagrams.
#include "sk2_net_room.hpp"

#include <cstddef>
#include <cstdint>

namespace sk2::net::room_wire {

constexpr std::size_t header_size = relay_overhead; // magic (4), version, type, a, b, token u32
constexpr std::size_t table_size = room_slots * 7;  // per slot: present u8, host u32, port u16
constexpr std::size_t min_forward = header_size + 1;
enum Type : std::uint8_t { type_hello = 1, type_challenge = 2, type_enter = 3, type_welcome = 4, type_keep = 5, type_state = 6, type_forward = 7, type_leave = 8, type_refuse = 9 };
constexpr std::uint8_t want_create = 1, want_join = 2;
constexpr std::uint8_t flag_locked = 1; // WELCOME, STATE: the room is locked; KEEP from slot 0: lock it
struct Header {
    std::uint8_t version = 0, type = 0, a = 0, b = 0;
    std::uint32_t token = 0;
};
std::uint32_t get32(const std::uint8_t* at) noexcept;
void put32(std::uint8_t* at, std::uint32_t value) noexcept;
// False: shorter than a header, or another magic. The version is NOT judged here: a REFUSE "version" must stay readable.
bool read_header(const std::uint8_t* data, std::size_t size, Header& out) noexcept;
void write_header(std::uint8_t* out, std::uint8_t type, std::uint8_t a, std::uint8_t b, std::uint32_t token) noexcept;
bool all_zero(const std::uint8_t* data, std::size_t size) noexcept;
bool valid_code(const std::uint8_t* code) noexcept; // room_code_size characters of the alphabet
void write_address(std::uint8_t* out, const Address& address) noexcept; // host u32, port u16
Address read_address(const std::uint8_t* in) noexcept;
void write_table(std::uint8_t* out, const RoomTable& table) noexcept;
// False: a present byte that is neither 0 nor 1, a present entry without a port, or an absent entry that is not zero.
bool read_table(const std::uint8_t* in, RoomTable& table) noexcept;

} // namespace sk2::net::room_wire
