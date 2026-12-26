#pragma once

// Wire format of the SK2 network transport, version 1 (internal header; the byte layouts are in protocol.cpp and in the
// transport report). Every multi-byte field is little-endian with an explicit width. decode() checks every length, count
// and range before it stores anything, accepts no trailing bytes, and never trusts a field it has not checked; what a
// field MEANS for a session (who owns a port, which frames exist) is checked by the endpoint.

#include "sk2_net.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace sk2::net::wire {

constexpr std::array<std::uint8_t, 4> magic{'S', 'K', '2', 'N'};
constexpr std::size_t header_size = 16;
constexpr std::size_t trailer_size = 4;        // CRC-32 of everything before it (accidental corruption only)
constexpr std::uint32_t no_echo = 0xFFFFFFFFu; // echo_hold: no stamp of the addressee is held
constexpr std::uint32_t no_hash = 0xFFFFFFFFu; // hash_seen: no hash of the addressee is held
constexpr std::int32_t no_advantage = INT32_MIN; // advantage_us: the sender has no sample yet
constexpr unsigned max_acks = port_count, max_blocks = 2 * port_count, max_block_frames = 32;

enum class Type : std::uint8_t { hello = 1, start = 2, input = 3, report = 4, hash = 5, bye = 6 };

struct Header {
    std::uint8_t version = protocol_version;
    Type type = Type::hello;
    std::uint8_t from = 0, to = 0;   // endpoint indices
    std::uint32_t from_epoch = 0;    // the sender's Config::nonce
    std::uint32_t to_epoch = 0;      // the addressee's nonce as the sender knows it; 0: not known yet (hello only)
};
struct Hello {
    std::uint8_t endpoints = 0, hash_interval = 0;
    std::uint8_t state = 0;          // 0 connecting, 1 ready, 2 start known
    std::uint8_t seen_mask = 0;      // bit e: a matching hello of endpoint e is held (own bit set)
    std::array<std::uint8_t, port_count> port_owner{}; // endpoint index or 0xFF
    std::array<std::uint8_t, identity_size> identity{};
    std::uint32_t stamp = 0, echo_stamp = 0, echo_hold = no_echo; // ping: see Report
};
struct Start {
    std::int32_t remaining_us = 0;   // from the moment of sending to frame 0, on endpoint 0's clock; may be negative
};
struct Ack {
    std::uint8_t port = 0;
    std::uint32_t next = 0;          // every frame below `next` of that port has been received
};
struct Block {
    std::uint8_t port = 0, count = 0; // count 1..32 consecutive frames starting at `first`
    std::uint32_t first = 0;
    std::array<PadInput, max_block_frames> inputs{};
};
struct Input {
    std::uint8_t ack_count = 0, block_count = 0;
    std::array<Ack, max_acks> acks{};
    std::array<Block, max_blocks> blocks{};
};
struct Report {
    std::uint32_t stamp = 0;         // sender's clock, microseconds, low 32 bits
    std::uint32_t echo_stamp = 0;    // the newest stamp received from the addressee ...
    std::uint32_t echo_hold = no_echo; // ... and for how long it has been held (microseconds); no_echo: none
    std::uint32_t head = 0;          // frames the sender has sent of its own ports
    std::int32_t advantage = 0;      // head minus the newest frame held from the addressee's ports
    std::int32_t advantage_us = no_advantage; // PeerStatus::local_advantage_us of the sender for the addressee; no_advantage: unknown
    std::uint32_t hash_seen = no_hash; // newest hash frame held from the addressee
};
struct HashEntry {
    std::uint32_t frame = 0;
    std::uint64_t hash = 0;
};
struct Hash {
    std::uint8_t count = 0;          // 1..8 entries, frames strictly ascending
    std::array<HashEntry, max_hashes> entries{};
};
struct Bye {
    std::uint8_t reason = 0;         // 0: quit, 1: stopped with an error
    std::uint8_t error = 0;          // reason 1: the sender's sk2::net::Error value; else 0
    std::uint32_t frame = 0;         // error == desync: the frame whose hash differed; else 0
};
// Only the member named by header.type is meaningful.
struct Message {
    Header header;
    Hello hello;
    Start start;
    Input input;
    Report report;
    Hash hash;
    Bye bye;
};

enum class Parse : std::uint8_t {
    ok,
    malformed, // right magic and version, wrong structure
    foreign,   // not this protocol (too short for a header, or another magic)
    version,   // this protocol, another version; only out.header.{version,type,from,to,from_epoch,to_epoch} are set
};

// Bytes written, or 0 when the message is not valid or does not fit.
std::size_t encode(const Message& message, std::uint8_t* out, std::size_t capacity) noexcept;
Parse decode(const std::uint8_t* data, std::size_t size, Message& out) noexcept;

} // namespace sk2::net::wire
