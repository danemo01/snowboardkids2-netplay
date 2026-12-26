// Wire format of the SK2 network transport, version 1. All integers little-endian.
//
// Every datagram is: header (16 bytes), body (by type), trailer (4 bytes). Sizes below include all three.
// Trailer: u32 CRC-32 (IEEE 802.3, reflected, as in zlib) of every byte before it. It catches accidental corruption
// only; it is not authentication. Header and trailer keep this shape in every later protocol version, so that a
// datagram of another version can be recognised as such (and a corrupted version byte cannot pass for one).
//
// Header, on every datagram:
//    0  u8[4]  magic "SK2N"
//    4  u8     version (1)
//    5  u8     type: 1 hello, 2 start, 3 input, 4 report, 5 hash, 6 bye
//    6  u8     from   (endpoint index 0..3)
//    7  u8     to     (endpoint index 0..3, != from)
//    8  u32    from_epoch (sender's run nonce, != 0)
//   12  u32    to_epoch   (addressee's run nonce as known to the sender; 0 allowed in a hello only)
// hello, 72 bytes:
//   16  u8     endpoints (2..4)          17  u8  hash_interval (>= 1)
//   18  u8     state (0 connecting, 1 ready, 2 start known)
//   19  u8     seen_mask (bit e: matching hello of endpoint e held; the sender's own bit is set)
//   20  u8[4]  port_owner (endpoint index or 0xFF)
//   24  u8[32] identity
//   56  u32    stamp      60  u32  echo_stamp      64  u32  echo_hold (0xFFFFFFFF: none)
// start, 24 bytes (from endpoint 0 only):
//   16  i32    remaining_us
// input, 24 + 5 * acks + sum(6 + 4 * count) bytes:
//   16  u8     ack_count (0..4)          17  u8  block_count (0..8); at least one of the two is non-zero
//   18  u16    0
//   then ack_count  x { u8 port, u32 next }              ports distinct
//   then block_count x { u8 port, u8 count (1..32), u32 first, count x { u16 buttons, i8 x, i8 y } }
// report, 48 bytes:
//   16  u32 stamp   20  u32 echo_stamp   24  u32 echo_hold   28  u32 head   32  i32 advantage   36  i32 advantage_us
//   40  u32 hash_seen
// hash, 24 + 12 * count bytes:
//   16  u8     count (1..8)              17  u8[3] 0
//   then count x { u32 frame, u64 hash }                  frames strictly ascending
// bye, 28 bytes:
//   16  u8     reason (0 quit, 1 stopped with an error)   17  u8  error (the sender's Error value when reason is 1)
//   18  u16    0                                           20  u32 frame (of a desync, else 0)
#include "protocol.hpp"

#include <cstring>

namespace sk2::net::wire {
namespace {

constexpr std::array<std::uint32_t, 256> make_crc_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t n = 0; n < 256; ++n) {
        std::uint32_t value = n;
        for (int bit = 0; bit < 8; ++bit) value = (value & 1) ? 0xEDB88320u ^ (value >> 1) : value >> 1;
        table[n] = value;
    }
    return table;
}
constexpr std::array<std::uint32_t, 256> crc_table = make_crc_table();
std::uint32_t crc32(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint32_t value = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) value = crc_table[(value ^ data[i]) & 0xFF] ^ (value >> 8);
    return value ^ 0xFFFFFFFFu;
}
std::uint32_t read_u32(const std::uint8_t* at) noexcept {
    return at[0] | (static_cast<std::uint32_t>(at[1]) << 8) | (static_cast<std::uint32_t>(at[2]) << 16) | (static_cast<std::uint32_t>(at[3]) << 24);
}

class Writer {
public:
    Writer(std::uint8_t* out, std::size_t capacity) noexcept : out_(out), capacity_(capacity) {}
    void u8(std::uint8_t value) noexcept {
        if (size_ < capacity_) out_[size_] = value;
        ++size_;
    }
    void u16(std::uint16_t value) noexcept { u8(static_cast<std::uint8_t>(value)); u8(static_cast<std::uint8_t>(value >> 8)); }
    void u32(std::uint32_t value) noexcept { u16(static_cast<std::uint16_t>(value)); u16(static_cast<std::uint16_t>(value >> 16)); }
    void u64(std::uint64_t value) noexcept { u32(static_cast<std::uint32_t>(value)); u32(static_cast<std::uint32_t>(value >> 32)); }
    void bytes(const std::uint8_t* data, std::size_t count) noexcept { for (std::size_t i = 0; i < count; ++i) u8(data[i]); }
    // 0 when the message did not fit.
    std::size_t size() const noexcept { return size_ <= capacity_ ? size_ : 0; }
private:
    std::uint8_t* out_;
    std::size_t capacity_, size_ = 0;
};

class Reader {
public:
    Reader(const std::uint8_t* data, std::size_t size) noexcept : data_(data), size_(size) {}
    // Every read is bounds-checked; after a failed read all further reads return 0 and ok() is false.
    std::uint8_t u8() noexcept {
        if (at_ >= size_) { ok_ = false; return 0; }
        return data_[at_++];
    }
    std::uint16_t u16() noexcept { const std::uint16_t low = u8(); return static_cast<std::uint16_t>(low | (u8() << 8)); }
    std::uint32_t u32() noexcept { const std::uint32_t low = u16(); return low | (static_cast<std::uint32_t>(u16()) << 16); }
    std::uint64_t u64() noexcept { const std::uint64_t low = u32(); return low | (static_cast<std::uint64_t>(u32()) << 32); }
    void bytes(std::uint8_t* out, std::size_t count) noexcept { for (std::size_t i = 0; i < count; ++i) out[i] = u8(); }
    bool ok() const noexcept { return ok_; }
    bool at_end() const noexcept { return ok_ && at_ == size_; }
private:
    const std::uint8_t* data_;
    std::size_t size_, at_ = 0;
    bool ok_ = true;
};

bool known(Type type) noexcept {
    switch (type) {
        case Type::hello: case Type::start: case Type::input: case Type::report: case Type::hash: case Type::bye: return true;
    }
    return false;
}

// The structural rules, shared by encode and decode.
bool valid(const Message& m) noexcept {
    const Header& h = m.header;
    if (h.version != protocol_version || !known(h.type)) return false;
    if (h.from >= max_endpoints || h.to >= max_endpoints || h.from == h.to || h.from_epoch == 0) return false;
    if (h.to_epoch == 0 && h.type != Type::hello) return false;
    switch (h.type) {
        case Type::hello: {
            const Hello& hello = m.hello;
            if (hello.endpoints < 2 || hello.endpoints > max_endpoints || h.from >= hello.endpoints || h.to >= hello.endpoints) return false;
            if (hello.hash_interval == 0 || hello.state > 2) return false;
            if ((hello.seen_mask >> hello.endpoints) != 0 || !(hello.seen_mask & (1u << h.from))) return false;
            for (const auto owner : hello.port_owner)
                if (owner != 0xFF && owner >= hello.endpoints) return false;
            return true;
        }
        case Type::start:
            return h.from == 0;
        case Type::input: {
            const Input& input = m.input;
            if (input.ack_count > max_acks || input.block_count > max_blocks || input.ack_count + input.block_count == 0) return false;
            unsigned acked = 0;
            for (unsigned i = 0; i < input.ack_count; ++i) {
                if (input.acks[i].port >= port_count || (acked & (1u << input.acks[i].port))) return false;
                acked |= 1u << input.acks[i].port;
            }
            for (unsigned i = 0; i < input.block_count; ++i) {
                const Block& block = input.blocks[i];
                if (block.port >= port_count || block.count == 0 || block.count > max_block_frames) return false;
                if (static_cast<std::uint64_t>(block.first) + block.count > 0xFFFFFFFFull) return false;
            }
            return true;
        }
        case Type::report:
            return true;
        case Type::hash: {
            const Hash& hash = m.hash;
            if (hash.count == 0 || hash.count > max_hashes) return false;
            for (unsigned i = 1; i < hash.count; ++i)
                if (hash.entries[i].frame <= hash.entries[i - 1].frame) return false;
            return true;
        }
        case Type::bye:
            return m.bye.reason <= 1 && (m.bye.reason == 1 || (m.bye.error == 0 && m.bye.frame == 0));
    }
    return false;
}

} // namespace

std::size_t encode(const Message& m, std::uint8_t* out, std::size_t capacity) noexcept {
    if (!valid(m)) return 0;
    Writer w(out, capacity);
    w.bytes(magic.data(), magic.size());
    w.u8(m.header.version);
    w.u8(static_cast<std::uint8_t>(m.header.type));
    w.u8(m.header.from);
    w.u8(m.header.to);
    w.u32(m.header.from_epoch);
    w.u32(m.header.to_epoch);
    switch (m.header.type) {
        case Type::hello:
            w.u8(m.hello.endpoints);
            w.u8(m.hello.hash_interval);
            w.u8(m.hello.state);
            w.u8(m.hello.seen_mask);
            w.bytes(m.hello.port_owner.data(), m.hello.port_owner.size());
            w.bytes(m.hello.identity.data(), m.hello.identity.size());
            w.u32(m.hello.stamp);
            w.u32(m.hello.echo_stamp);
            w.u32(m.hello.echo_hold);
            break;
        case Type::start:
            w.u32(static_cast<std::uint32_t>(m.start.remaining_us));
            break;
        case Type::input:
            w.u8(m.input.ack_count);
            w.u8(m.input.block_count);
            w.u16(0);
            for (unsigned i = 0; i < m.input.ack_count; ++i) {
                w.u8(m.input.acks[i].port);
                w.u32(m.input.acks[i].next);
            }
            for (unsigned i = 0; i < m.input.block_count; ++i) {
                const Block& block = m.input.blocks[i];
                w.u8(block.port);
                w.u8(block.count);
                w.u32(block.first);
                for (unsigned frame = 0; frame < block.count; ++frame) {
                    w.u16(block.inputs[frame].buttons);
                    w.u8(static_cast<std::uint8_t>(block.inputs[frame].x));
                    w.u8(static_cast<std::uint8_t>(block.inputs[frame].y));
                }
            }
            break;
        case Type::report:
            w.u32(m.report.stamp);
            w.u32(m.report.echo_stamp);
            w.u32(m.report.echo_hold);
            w.u32(m.report.head);
            w.u32(static_cast<std::uint32_t>(m.report.advantage));
            w.u32(static_cast<std::uint32_t>(m.report.advantage_us));
            w.u32(m.report.hash_seen);
            break;
        case Type::hash:
            w.u8(m.hash.count);
            w.u8(0); w.u8(0); w.u8(0);
            for (unsigned i = 0; i < m.hash.count; ++i) {
                w.u32(m.hash.entries[i].frame);
                w.u64(m.hash.entries[i].hash);
            }
            break;
        case Type::bye:
            w.u8(m.bye.reason);
            w.u8(m.bye.error);
            w.u16(0);
            w.u32(m.bye.frame);
            break;
    }
    const std::size_t body = w.size();
    if (body == 0 || body + trailer_size > capacity || body + trailer_size > max_datagram) return 0;
    const std::uint32_t check = crc32(out, body);
    for (unsigned i = 0; i < 4; ++i) out[body + i] = static_cast<std::uint8_t>(check >> (8 * i));
    return body + trailer_size;
}

Parse decode(const std::uint8_t* data, std::size_t size, Message& m) noexcept {
    if (data == nullptr || size < header_size + trailer_size || std::memcmp(data, magic.data(), magic.size()) != 0) return Parse::foreign;
    if (size > max_datagram) return Parse::malformed;
    if (crc32(data, size - trailer_size) != read_u32(data + size - trailer_size)) return Parse::malformed; // corrupted
    Reader r(data + magic.size(), size - magic.size() - trailer_size);
    Header& h = m.header;
    h.version = r.u8();
    h.type = static_cast<Type>(r.u8());
    h.from = r.u8();
    h.to = r.u8();
    h.from_epoch = r.u32();
    h.to_epoch = r.u32();
    if (h.version != protocol_version) return Parse::version;
    if (!known(h.type)) return Parse::malformed;
    bool zero = true; // reserved bytes
    switch (h.type) {
        case Type::hello:
            m.hello.endpoints = r.u8();
            m.hello.hash_interval = r.u8();
            m.hello.state = r.u8();
            m.hello.seen_mask = r.u8();
            r.bytes(m.hello.port_owner.data(), m.hello.port_owner.size());
            r.bytes(m.hello.identity.data(), m.hello.identity.size());
            m.hello.stamp = r.u32();
            m.hello.echo_stamp = r.u32();
            m.hello.echo_hold = r.u32();
            break;
        case Type::start:
            m.start.remaining_us = static_cast<std::int32_t>(r.u32());
            break;
        case Type::input: {
            Input& input = m.input;
            input.ack_count = r.u8();
            input.block_count = r.u8();
            zero = r.u16() == 0;
            if (!r.ok() || input.ack_count > max_acks || input.block_count > max_blocks) return Parse::malformed;
            for (unsigned i = 0; i < input.ack_count; ++i) {
                input.acks[i].port = r.u8();
                input.acks[i].next = r.u32();
            }
            for (unsigned i = 0; i < input.block_count; ++i) {
                Block& block = input.blocks[i];
                block.port = r.u8();
                block.count = r.u8();
                block.first = r.u32();
                if (!r.ok() || block.count == 0 || block.count > max_block_frames) return Parse::malformed;
                for (unsigned frame = 0; frame < block.count; ++frame) {
                    block.inputs[frame].buttons = r.u16();
                    block.inputs[frame].x = static_cast<std::int8_t>(r.u8());
                    block.inputs[frame].y = static_cast<std::int8_t>(r.u8());
                }
            }
            break;
        }
        case Type::report:
            m.report.stamp = r.u32();
            m.report.echo_stamp = r.u32();
            m.report.echo_hold = r.u32();
            m.report.head = r.u32();
            m.report.advantage = static_cast<std::int32_t>(r.u32());
            m.report.advantage_us = static_cast<std::int32_t>(r.u32());
            m.report.hash_seen = r.u32();
            break;
        case Type::hash:
            m.hash.count = r.u8();
            zero = r.u8() == 0;
            zero = (r.u8() == 0) && zero;
            zero = (r.u8() == 0) && zero;
            if (!r.ok() || m.hash.count == 0 || m.hash.count > max_hashes) return Parse::malformed;
            for (unsigned i = 0; i < m.hash.count; ++i) {
                m.hash.entries[i].frame = r.u32();
                m.hash.entries[i].hash = r.u64();
            }
            break;
        case Type::bye:
            m.bye.reason = r.u8();
            m.bye.error = r.u8();
            zero = r.u16() == 0;
            m.bye.frame = r.u32();
            break;
    }
    // Exactly the bytes of the message, reserved bytes zero, and every structural rule.
    if (!r.at_end() || !zero || !valid(m)) return Parse::malformed;
    return Parse::ok;
}

} // namespace sk2::net::wire
