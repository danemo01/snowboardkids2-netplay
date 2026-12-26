// SK2 network transport: the endpoint state machine (handshake, start agreement, input streams with acknowledgement and
// repair, ping and frame advantage, state hashes, goodbye and timeouts). Transport and time are injected (Link, Clock);
// nothing here blocks, allocates after construction (apart from the one error text), or runs on another thread.
#include "sk2_net.hpp"

#include "protocol.hpp"

#include <algorithm>
#include <bitset>
#include <cstdio>
#include <cstring>
#include <new>

namespace sk2::net {
namespace {

constexpr unsigned hash_slots = 64;              // state hashes remembered per side (64 * hash_interval frames)
constexpr unsigned max_receive_per_poll = 512;   // datagrams handled by one poll()
constexpr std::uint32_t max_frame = 0xFFFFFFF0u; // frame numbers are 32 bits on the wire
constexpr std::uint32_t max_rtt_sample_us = 10'000'000;
constexpr unsigned advantage_ring = 64;          // frames whose production and arrival times are remembered
constexpr unsigned advantage_window = 8;         // the advantage in time is the smallest of this many frames
constexpr std::int64_t max_advantage_us = 60'000'000;

struct LocalPort {
    std::uint32_t next = 0; // frames [base, next) are held; `next` is the frame send_local expects
    std::uint32_t base = 0; // every peer has acknowledged the frames below
    std::array<PadInput, send_history> ring{};
};
struct RemotePort {
    std::uint32_t next_deliver = 0; // what next() hands out
    std::uint32_t next_contig = 0;  // every frame below has been received: the acknowledgement sent to the owner
    std::uint32_t highest = 0;      // newest frame received, plus one
    std::array<PadInput, receive_window> ring{}; // frames [next_deliver, next_deliver + receive_window)
    std::bitset<receive_window> present;
};
struct HashSlot {
    std::uint32_t frame = 0;
    std::uint64_t hash = 0;
    bool valid = false, compared = false;
};
struct Peer {
    bool exists = false;
    std::uint32_t epoch = 0; // the peer's run nonce, latched from its hello
    bool hello_ok = false;   // a matching hello is held
    std::uint8_t their_state = 0, their_seen = 0;
    bool start_acked = false;
    bool gone = false;       // a finite session: it said goodbye after it had sent everything; nothing more is expected from it
    std::uint32_t answered_epoch = 0; // answer_stopped: the asker's run that was answered, and how often
    unsigned answers = 0;
    bool heard = false;
    std::uint64_t last_heard = 0;
    bool have_stamp = false;
    std::uint32_t their_stamp = 0;
    std::uint64_t their_stamp_at = 0;
    bool have_rtt = false;
    std::uint32_t rtt = 0, rtt_min = 0;
    std::uint64_t next_hello = 0, next_start = 0, next_report = 0, last_input_send = 0, ack_dirty_since = 0;
    std::uint64_t epoch_since = 0; // when the current epoch was latched
    bool input_dirty = false, ack_dirty = false, hash_dirty = false;
    bool ack_urgent = false, repair_now = false; // the repair exchange is clocked by the round trip, not by the tick
    std::int32_t remote_advantage = 0;
    // The advantage in time (PeerStatus::local_advantage_us): when this peer's frame f arrived as its newest, for the frames
    // this endpoint has not produced yet; the last samples; and what the peer reported.
    std::array<std::uint64_t, advantage_ring> arrival_at{};
    std::array<std::uint32_t, advantage_ring> arrival_frame{}; // frame + 1; 0: none
    std::uint32_t arrival_highest = 0;                         // the newest frame that arrived from this peer, plus one
    std::array<std::int32_t, advantage_window> advantage_samples{};
    unsigned advantage_count = 0, advantage_next = 0;
    std::int32_t remote_advantage_us = wire::no_advantage;
    std::uint32_t their_hash_seen = wire::no_hash;      // newest of my hashes the peer holds
    std::array<std::uint32_t, port_count> acked{};      // the peer's acknowledgement of my ports
    std::array<std::uint32_t, port_count> repair_from{}; // last repair block sent: its first frame ...
    std::array<std::uint64_t, port_count> repair_at{};   // ... and when
    std::array<bool, port_count> repair_sent{};
    std::array<HashSlot, hash_slots> hashes{};          // the peer's hashes
    bool have_hash = false;
    std::uint32_t newest_hash = 0;
    bool have_identity = false;                          // their_identity is what the peer's last hello carried
    std::array<std::uint8_t, identity_size> their_identity{};
    bool hash_verified = false;
    std::uint32_t hash_verified_frame = 0;
    PeerStatus counters; // only the counter fields
};

void hex(char* out, const std::uint8_t* data, std::size_t count) noexcept {
    static const char digits[] = "0123456789abcdef";
    for (std::size_t i = 0; i < count; ++i) {
        out[2 * i] = digits[data[i] >> 4];
        out[2 * i + 1] = digits[data[i] & 15];
    }
    out[2 * count] = '\0';
}

} // namespace

struct Endpoint::Impl {
    Config config;
    Link& link;
    Clock& clock;
    State state = State::connecting;
    Error error = Error::none;
    std::string message;
    bool closed = false, app_ready = false, start_known = false;
    std::uint64_t created = 0, now = 0, start_time = 0, start_known_at = 0;
    std::int64_t start_late = 0;
    std::array<Peer, max_endpoints> peers{};
    std::array<LocalPort, port_count> local{};
    std::array<std::uint64_t, advantage_ring> produced_at{};     // when this endpoint produced its frame f (send_local) ...
    std::array<std::uint32_t, advantage_ring> produced_frame{};  // ... for frame + 1 (0: none)
    std::uint32_t produced_next = 0;                             // every frame below has been produced
    std::array<RemotePort, port_count> remote{};
    std::array<HashSlot, hash_slots> hashes{}; // my hashes
    bool have_hash = false;
    std::uint32_t newest_hash = 0;
    Counters counters;
    int failed_peer = -1; // the endpoint a failure is about, when it is about one
    // Before the start: a peer said goodbye with an error (it refused the session), and when. Its own hello normally shows
    // the difference here first; if none comes, this endpoint stops too instead of waiting for a session that cannot form.
    std::array<std::uint8_t, max_endpoints> refused{};
    std::array<std::uint64_t, max_endpoints> refused_at{};

    Impl(const Config& c, Link& l, Clock& k) noexcept : config(c), link(l), clock(k) {}

    unsigned self() const noexcept { return config.self; }
    bool mine(unsigned port) const noexcept { return port < port_count && config.port_owner[port] == static_cast<std::int8_t>(config.self); }
    bool owned_by(unsigned port, unsigned endpoint) const noexcept {
        return port < port_count && config.port_owner[port] == static_cast<std::int8_t>(endpoint);
    }
    bool stopped() const noexcept { return state == State::failed || state == State::closed; }

    // ---- sending --------------------------------------------------------------------------------------------------
    bool send(unsigned k, wire::Message& m) noexcept {
        Peer& p = peers[k];
        m.header.version = protocol_version;
        m.header.from = static_cast<std::uint8_t>(self());
        m.header.to = static_cast<std::uint8_t>(k);
        m.header.from_epoch = config.nonce;
        m.header.to_epoch = p.epoch;
        std::uint8_t buffer[max_datagram];
        const std::size_t size = wire::encode(m, buffer, sizeof buffer);
        if (size == 0 || !link.send(k, buffer, size)) {
            ++p.counters.send_failures;
            return false;
        }
        ++p.counters.datagrams_sent;
        p.counters.bytes_sent += size;
        return true;
    }
    void send_bye(std::uint8_t reason, unsigned copies, std::uint32_t frame = 0) noexcept {
        for (unsigned k = 0; k < config.endpoints; ++k) {
            if (!peers[k].exists || peers[k].epoch == 0 || peers[k].gone) continue;
            wire::Message m;
            m.header.type = wire::Type::bye;
            m.bye.reason = reason;
            m.bye.error = reason == 1 ? static_cast<std::uint8_t>(error) : 0;
            m.bye.frame = frame;
            for (unsigned copy = 0; copy < copies; ++copy) send(k, m);
        }
    }
    // Sticky. The peers are told (best effort), with the frame when it is a desync, so that every machine reports the
    // same cause instead of "a peer stopped".
    void fail(Error code, const std::string& text, std::uint32_t frame = 0, int peer = -1) noexcept {
        if (stopped()) return;
        error = code;
        message = text;
        failed_peer = peer;
        state = State::failed;
        if (code != Error::config) send_bye(1, 2, frame);
        for (auto& p : peers) p.next_hello = now + config.hello_interval_us; // what was said just now is not repeated at once (answer_stopped)
    }

    // ---- status helpers -------------------------------------------------------------------------------------------
    bool linked(unsigned k) const noexcept { return peers[k].hello_ok && (peers[k].their_seen & (1u << self())) != 0; }
    bool linked_all() const noexcept {
        for (unsigned k = 0; k < config.endpoints; ++k)
            if (peers[k].exists && !linked(k)) return false;
        return true;
    }
    std::uint32_t head() const noexcept { // frames sent of my ports
        std::uint32_t most = 0;
        for (unsigned port = 0; port < port_count; ++port)
            if (mine(port)) most = std::max(most, local[port].next);
        return most;
    }
    std::uint32_t head_seen(unsigned k) const noexcept { // newest frame held of endpoint k's ports, plus one
        std::uint32_t most = 0;
        for (unsigned port = 0; port < port_count; ++port)
            if (owned_by(port, k)) most = std::max(most, remote[port].highest);
        return most;
    }
    std::int32_t advantage(unsigned k) const noexcept {
        return static_cast<std::int32_t>(static_cast<std::int64_t>(head()) - static_cast<std::int64_t>(head_seen(k)));
    }
    // The advantage in time. One sample per frame f and peer: (when the peer's frame f arrived) - (when this endpoint produced
    // its own frame f), taken when the later of the two happens. Both machines produce frame f at the same tick, so the sample
    // is the one-way latency plus the offset between the two tick clocks.
    void advantage_sample(Peer& p, std::int64_t us) noexcept {
        p.advantage_samples[p.advantage_next] = static_cast<std::int32_t>(std::clamp<std::int64_t>(us, -max_advantage_us, max_advantage_us));
        p.advantage_next = (p.advantage_next + 1) % advantage_window;
        if (p.advantage_count < advantage_window) ++p.advantage_count;
    }
    void note_produced(std::uint32_t frame) noexcept { // send_local: the first local port that sends `frame`
        if (frame < produced_next) return;
        const std::uint64_t at = clock.now_us();
        const std::size_t slot = frame % advantage_ring;
        produced_at[slot] = at;
        produced_frame[slot] = frame + 1;
        produced_next = frame + 1;
        for (Peer& p : peers)
            if (p.exists && p.arrival_frame[slot] == frame + 1) // the peer's frame was here first: it is ahead
                advantage_sample(p, static_cast<std::int64_t>(p.arrival_at[slot]) - static_cast<std::int64_t>(at));
    }
    void note_arrival(Peer& p, std::uint32_t frame) noexcept { // a frame newer than any this peer sent before (not a repair)
        if (frame < p.arrival_highest) return;
        p.arrival_highest = frame + 1;
        const std::size_t slot = frame % advantage_ring;
        if (produced_frame[slot] == frame + 1) {
            advantage_sample(p, static_cast<std::int64_t>(now) - static_cast<std::int64_t>(produced_at[slot]));
        } else if (frame >= produced_next) {
            p.arrival_at[slot] = now;
            p.arrival_frame[slot] = frame + 1;
        }
    }
    // The smallest of the last samples: a datagram that was delayed or lost and repeated arrives late, never early. A peer
    // whose next frame is overdue by more than one of this endpoint's own frames is at least that late, without waiting for
    // the frame to come (a peer that stands still shows at once).
    bool advantage_us(unsigned k, std::int32_t& out) const noexcept {
        const Peer& p = peers[k];
        bool known = p.advantage_count != 0;
        std::int64_t value = 0;
        for (unsigned n = 0; n < p.advantage_count; ++n) value = n == 0 ? p.advantage_samples[n] : std::min<std::int64_t>(value, p.advantage_samples[n]);
        std::uint32_t overdue = p.arrival_highest + 1; // this endpoint's frame after the one the peer owes
        if (overdue < produced_next) {
            if (produced_next - overdue >= advantage_ring) overdue = produced_next - (advantage_ring - 1); // the oldest that is remembered
            const std::size_t slot = overdue % advantage_ring;
            if (produced_frame[slot] == overdue + 1 && now >= produced_at[slot]) {
                const std::int64_t pending = static_cast<std::int64_t>(now - produced_at[slot]);
                value = known ? std::max(value, pending) : pending;
                known = true;
            }
        }
        out = static_cast<std::int32_t>(std::clamp<std::int64_t>(value, -max_advantage_us, max_advantage_us));
        return known;
    }

    // ---- ping -----------------------------------------------------------------------------------------------------
    void note_stamp(Peer& p, std::uint32_t stamp) noexcept {
        if (p.have_stamp && static_cast<std::int32_t>(stamp - p.their_stamp) <= 0) return; // an older or repeated datagram
        p.their_stamp = stamp;
        p.their_stamp_at = now;
        p.have_stamp = true;
    }
    void note_echo(Peer& p, std::uint32_t echo_stamp, std::uint32_t echo_hold) noexcept {
        if (echo_hold == wire::no_echo) return;
        const std::uint32_t elapsed = static_cast<std::uint32_t>(now) - echo_stamp;
        if (elapsed < echo_hold || elapsed - echo_hold > max_rtt_sample_us) return; // not a stamp of this run
        const std::uint32_t sample = elapsed - echo_hold;
        p.rtt_min = p.have_rtt ? std::min(p.rtt_min, sample) : sample;
        p.rtt = p.have_rtt ? static_cast<std::uint32_t>((7ull * p.rtt + sample) / 8) : sample;
        p.have_rtt = true;
    }
    void fill_ping(const Peer& p, std::uint32_t& stamp, std::uint32_t& echo_stamp, std::uint32_t& echo_hold) const noexcept {
        stamp = static_cast<std::uint32_t>(now);
        echo_stamp = 0;
        echo_hold = wire::no_echo;
        if (p.have_stamp) {
            echo_stamp = p.their_stamp;
            echo_hold = static_cast<std::uint32_t>(std::min<std::uint64_t>(now - p.their_stamp_at, wire::no_echo - 1));
        }
    }

    // ---- handshake ------------------------------------------------------------------------------------------------
    std::uint8_t advertised_state() const noexcept { return stopped() ? 0 : start_known ? 2 : (linked_all() && app_ready ? 1 : 0); }
    void send_hello(unsigned k) noexcept {
        wire::Message m;
        m.header.type = wire::Type::hello;
        m.hello.endpoints = static_cast<std::uint8_t>(config.endpoints);
        m.hello.hash_interval = static_cast<std::uint8_t>(config.hash_interval);
        m.hello.state = advertised_state();
        m.hello.seen_mask = static_cast<std::uint8_t>(1u << self());
        for (unsigned e = 0; e < config.endpoints; ++e)
            if (peers[e].hello_ok) m.hello.seen_mask |= static_cast<std::uint8_t>(1u << e);
        for (unsigned port = 0; port < port_count; ++port)
            m.hello.port_owner[port] = config.port_owner[port] < 0 ? 0xFF : static_cast<std::uint8_t>(config.port_owner[port]);
        m.hello.identity = config.identity;
        fill_ping(peers[k], m.hello.stamp, m.hello.echo_stamp, m.hello.echo_hold);
        send(k, m);
    }
    // What differs between my configuration and a peer's hello, or an empty string.
    std::string difference(const wire::Hello& hello) const {
        char text[200];
        if (hello.endpoints != config.endpoints) {
            std::snprintf(text, sizeof text, "endpoint count: local %u, remote %u", config.endpoints, hello.endpoints);
            return text;
        }
        for (unsigned port = 0; port < port_count; ++port) {
            const std::uint8_t own = config.port_owner[port] < 0 ? 0xFF : static_cast<std::uint8_t>(config.port_owner[port]);
            if (hello.port_owner[port] == own) continue;
            const auto name = [](std::uint8_t owner, char* out) { if (owner == 0xFF) std::snprintf(out, 16, "nobody"); else std::snprintf(out, 16, "endpoint %u", owner); };
            char mine_text[16], theirs[16];
            name(own, mine_text);
            name(hello.port_owner[port], theirs);
            std::snprintf(text, sizeof text, "port map: port %u belongs to %s locally and to %s remotely", port, mine_text, theirs);
            return text;
        }
        if (hello.hash_interval != config.hash_interval) {
            std::snprintf(text, sizeof text, "hash interval: local %u, remote %u", config.hash_interval, hello.hash_interval);
            return text;
        }
        if (hello.identity != config.identity) {
            char mine_hex[17], theirs[17];
            hex(mine_hex, config.identity.data(), 8);
            hex(theirs, hello.identity.data(), 8);
            std::snprintf(text, sizeof text, "identity digest: local %s..., remote %s...", mine_hex, theirs);
            return text;
        }
        return {};
    }
    void reset_link(Peer& p) noexcept { // the peer's program was restarted before the start
        p.epoch = 0;
        p.hello_ok = false;
        p.their_state = p.their_seen = 0;
        p.start_acked = false;
        p.have_stamp = false;
        p.have_rtt = false;
        p.rtt = p.rtt_min = 0;
    }
    void on_hello(unsigned k, const wire::Message& m) noexcept {
        Peer& p = peers[k];
        if (p.epoch != 0 && m.header.from_epoch != p.epoch) {
            if (start_known) { ++counters.foreign; return; } // another incarnation of the peer cannot join a started session
            reset_link(p);
        }
        p.their_identity = m.hello.identity; // kept also when it differs: the caller may want to say in what
        p.have_identity = true;
        if (!start_known) {
            const std::string what = difference(m.hello);
            if (!what.empty()) {
                // The peer can see the difference only from a hello of this side, and may not have had one yet (this
                // endpoint may fail in its very first poll): send it now, so that both machines name the cause. Every
                // other peer gets one too: it may be waiting for exactly this endpoint, and compares for itself.
                for (unsigned j = 0; j < config.endpoints; ++j)
                    if (peers[j].exists) send_hello(j);
                send_hello(k);
                fail(Error::identity, "identity mismatch with endpoint " + std::to_string(k) + ": " + what, 0, static_cast<int>(k));
                return;
            }
        }
        if (p.epoch != m.header.from_epoch) p.epoch_since = now;
        p.epoch = m.header.from_epoch;
        p.hello_ok = true;
        p.their_state = m.hello.state;
        p.their_seen = m.hello.seen_mask;
        if (m.hello.state == 2) p.start_acked = true;
        note_stamp(p, m.hello.stamp);
        note_echo(p, m.hello.echo_stamp, m.hello.echo_hold);
    }
    void on_start(const wire::Message& m) noexcept {
        if (self() == 0 || start_known) return;
        if (!linked_all() || !app_ready) return; // not ready: endpoint 0 keeps repeating the announcement
        const Peer& host = peers[0];
        const std::int64_t one_way = host.have_rtt ? host.rtt_min / 2 : 0;
        const std::int64_t ideal = static_cast<std::int64_t>(now) + m.start.remaining_us - one_way;
        if (ideal < static_cast<std::int64_t>(now)) {
            start_late = static_cast<std::int64_t>(now) - ideal;
            start_time = now;
        } else {
            start_time = static_cast<std::uint64_t>(ideal);
        }
        start_known = true;
        start_known_at = now;
        state = State::starting;
    }

    // ---- input streams --------------------------------------------------------------------------------------------
    void trim(unsigned port) noexcept {
        LocalPort& lp = local[port];
        std::uint32_t least = lp.next;
        for (unsigned k = 0; k < config.endpoints; ++k)
            if (peers[k].exists && !peers[k].gone) least = std::min(least, peers[k].acked[port]);
        lp.base = std::max(lp.base, least);
    }
    void on_input(unsigned k, const wire::Message& m) noexcept {
        Peer& p = peers[k];
        const wire::Input& input = m.input;
        // Meaning: an acknowledgement names one of my ports and frames I have sent; a block names a port of the sender.
        for (unsigned i = 0; i < input.ack_count; ++i)
            if (!mine(input.acks[i].port) || input.acks[i].next > local[input.acks[i].port].next) { ++counters.malformed; return; }
        for (unsigned i = 0; i < input.block_count; ++i)
            if (!owned_by(input.blocks[i].port, k)) { ++counters.malformed; return; }
        p.start_acked = true;
        for (unsigned i = 0; i < input.ack_count; ++i) {
            const unsigned port = input.acks[i].port;
            if (input.acks[i].next > p.acked[port]) {
                p.acked[port] = input.acks[i].next;
                trim(port);
                // The peer got further but is still below the live block: its next repair block goes out at once.
                if (local[port].next > config.redundancy && p.acked[port] < local[port].next - config.redundancy) p.repair_now = true;
            }
        }
        for (unsigned i = 0; i < input.block_count; ++i) {
            const wire::Block& block = input.blocks[i];
            RemotePort& rp = remote[block.port];
            for (unsigned n = 0; n < block.count; ++n) {
                const std::uint32_t frame = block.first + n;
                if (frame < rp.next_deliver) { ++p.counters.input_frames_duplicate; continue; } // already handed out
                if (frame - rp.next_deliver >= receive_window) { ++p.counters.input_frames_out_of_window; continue; }
                const std::size_t slot = frame % receive_window;
                if (rp.present[slot]) {
                    if (!(rp.ring[slot] == block.inputs[n])) {
                        char text[160];
                        std::snprintf(text, sizeof text, "endpoint %u sent two different inputs for port %u frame %u", k, static_cast<unsigned>(block.port), frame);
                        fail(Error::protocol, text, 0, static_cast<int>(k));
                        return;
                    }
                    ++p.counters.input_frames_duplicate;
                    continue;
                }
                rp.ring[slot] = block.inputs[n];
                rp.present[slot] = true;
                if (frame + 1 > rp.highest) note_arrival(p, frame);
                rp.highest = std::max(rp.highest, frame + 1);
                ++p.counters.input_frames_new;
            }
            const std::uint32_t before = rp.next_contig;
            while (rp.next_contig - rp.next_deliver < receive_window && rp.present[rp.next_contig % receive_window]) ++rp.next_contig;
            // Also when the sender repeats frames this side has acknowledged: its copy of the acknowledgement is older
            // than ours (still in flight, or lost). Without a new one the last frames of a stream are repeated forever.
            if (rp.next_contig != before || block.first < before) {
                if (!p.ack_dirty) p.ack_dirty_since = now;
                p.ack_dirty = true;
                // Progress, and a hole remains that the peer's next live block cannot fill: ask for the rest at once.
                if (rp.next_contig != before && rp.highest - rp.next_contig > config.redundancy) p.ack_urgent = true;
            }
        }
    }
    // One input datagram: always the acknowledgements; with `blocks` also the unacknowledged frames of the local ports.
    // An acknowledgement that found no input datagram to ride on within ack_delay goes out alone (blocks == false).
    void send_input(unsigned k, bool blocks) noexcept {
        Peer& p = peers[k];
        wire::Message m;
        m.header.type = wire::Type::input;
        wire::Input& input = m.input;
        for (unsigned port = 0; port < port_count; ++port)
            if (owned_by(port, k)) input.acks[input.ack_count++] = {static_cast<std::uint8_t>(port), remote[port].next_contig};
        std::uint64_t retry = p.have_rtt ? p.rtt + config.resend_interval_us : 2 * config.resend_interval_us;
        retry = std::clamp<std::uint64_t>(retry, 2 * config.resend_interval_us, 1'000'000);
        const auto add = [&](unsigned port, std::uint32_t first, std::uint32_t count) {
            wire::Block& block = input.blocks[input.block_count++];
            block.port = static_cast<std::uint8_t>(port);
            block.count = static_cast<std::uint8_t>(count);
            block.first = first;
            for (std::uint32_t n = 0; n < count; ++n) block.inputs[n] = local[port].ring[(first + n) % send_history];
            p.counters.input_frames_sent += count;
        };
        for (unsigned port = 0; port < port_count && blocks; ++port) {
            if (!mine(port)) continue;
            const LocalPort& lp = local[port];
            const std::uint32_t acked = p.acked[port];
            // Live block: the newest frames, at most `redundancy` of them, without what the peer has acknowledged.
            const std::uint32_t live = std::max(acked, lp.next > config.redundancy ? lp.next - config.redundancy : 0);
            // Repair block: the peer's contiguous hole lies below the live block. Sent from the hole itself, again
            // only after `retry`, and always computed from the newest acknowledgement (nothing is queued).
            if (acked < live && (!p.repair_sent[port] || p.repair_from[port] != acked || now - p.repair_at[port] >= retry)) {
                const std::uint32_t count = std::min<std::uint32_t>(repair_run, live - acked);
                add(port, acked, count);
                p.repair_sent[port] = true;
                p.repair_from[port] = acked;
                p.repair_at[port] = now;
                ++p.counters.repair_blocks_sent;
                p.counters.repair_frames_sent += count;
            }
            if (live < lp.next) add(port, live, lp.next - live);
        }
        send(k, m);
        p.ack_dirty = p.ack_urgent = false;
        if (blocks) {
            p.input_dirty = p.repair_now = false;
            p.last_input_send = now;
        }
    }
    bool unacknowledged(const Peer& p) const noexcept {
        for (unsigned port = 0; port < port_count; ++port)
            if (mine(port) && p.acked[port] < local[port].next) return true;
        return false;
    }
    // A finite session (Config::total_frames): every frame of every port of endpoint k is held.
    bool delivered_all(unsigned k) const noexcept {
        if (config.total_frames == 0) return false;
        for (unsigned port = 0; port < port_count; ++port)
            if (owned_by(port, k) && remote[port].next_contig < config.total_frames) return false;
        return true;
    }

    // ---- report and hashes ----------------------------------------------------------------------------------------
    void send_report(unsigned k) noexcept {
        Peer& p = peers[k];
        wire::Message m;
        m.header.type = wire::Type::report;
        fill_ping(p, m.report.stamp, m.report.echo_stamp, m.report.echo_hold);
        m.report.head = head();
        m.report.advantage = advantage(k);
        if (!advantage_us(k, m.report.advantage_us)) m.report.advantage_us = wire::no_advantage;
        m.report.hash_seen = p.have_hash ? p.newest_hash : wire::no_hash;
        send(k, m);
    }
    void on_report(unsigned k, const wire::Message& m) noexcept {
        Peer& p = peers[k];
        p.start_acked = true;
        note_stamp(p, m.report.stamp);
        note_echo(p, m.report.echo_stamp, m.report.echo_hold);
        p.remote_advantage = m.report.advantage;
        p.remote_advantage_us = m.report.advantage_us;
        p.their_hash_seen = m.report.hash_seen;
    }
    HashSlot& slot_of(std::array<HashSlot, hash_slots>& table, std::uint32_t frame) noexcept {
        return table[(frame / config.hash_interval) % hash_slots];
    }
    void compare(unsigned k, std::uint32_t frame) noexcept {
        Peer& p = peers[k];
        const HashSlot& mine_slot = slot_of(hashes, frame);
        HashSlot& theirs = slot_of(p.hashes, frame);
        if (!mine_slot.valid || mine_slot.frame != frame || !theirs.valid || theirs.frame != frame || theirs.compared) return;
        theirs.compared = true;
        ++p.counters.hashes_compared;
        if (mine_slot.hash != theirs.hash) {
            char text[200];
            std::snprintf(text, sizeof text, "desync at frame %u: local %016llx remote %016llx (endpoint %u)", frame,
                          static_cast<unsigned long long>(mine_slot.hash), static_cast<unsigned long long>(theirs.hash), k);
            fail(Error::desync, text, frame, static_cast<int>(k));
            return;
        }
        if (!p.hash_verified || frame > p.hash_verified_frame) p.hash_verified_frame = frame;
        p.hash_verified = true;
    }
    void on_hash(unsigned k, const wire::Message& m) noexcept {
        Peer& p = peers[k];
        for (unsigned i = 0; i < m.hash.count; ++i)
            if (m.hash.entries[i].frame % config.hash_interval != 0) { ++counters.malformed; return; }
        for (unsigned i = 0; i < m.hash.count && !stopped(); ++i) {
            const wire::HashEntry& entry = m.hash.entries[i];
            HashSlot& slot = slot_of(p.hashes, entry.frame);
            if (slot.valid && slot.frame == entry.frame) continue;      // a repeat: the first value stands
            if (slot.valid && slot.frame > entry.frame) continue;       // older than what the slot now holds
            slot = {entry.frame, entry.hash, true, false};
            if (!p.have_hash || entry.frame > p.newest_hash) p.newest_hash = entry.frame;
            p.have_hash = true;
            compare(k, entry.frame);
        }
    }
    void send_hash(unsigned k) noexcept {
        wire::Message m;
        m.header.type = wire::Type::hash;
        // The newest hashes, oldest first.
        std::array<wire::HashEntry, max_hashes> newest{};
        unsigned count = 0;
        for (std::uint32_t frame = newest_hash; count < max_hashes; frame -= config.hash_interval) {
            const HashSlot& slot = slot_of(hashes, frame);
            if (!slot.valid || slot.frame != frame) break;
            newest[count++] = {slot.frame, slot.hash};
            if (frame < config.hash_interval) break;
        }
        m.hash.count = static_cast<std::uint8_t>(count);
        for (unsigned i = 0; i < count; ++i) m.hash.entries[i] = newest[count - 1 - i];
        if (count != 0) send(k, m);
        peers[k].hash_dirty = false;
    }

    // ---- receive --------------------------------------------------------------------------------------------------
    void handle(unsigned k, const std::uint8_t* data, std::size_t size) noexcept {
        wire::Message m;
        const wire::Parse parse = wire::decode(data, size, m);
        if (parse == wire::Parse::foreign) { ++counters.foreign; return; }
        if (parse == wire::Parse::malformed) { ++counters.malformed; return; }
        if (k < config.endpoints && peers[k].exists && (m.header.from != k || m.header.to != self())) {
            ++peers[k].counters.misaddressed;
            peers[k].counters.misaddressed_from = m.header.from;
            peers[k].counters.misaddressed_to = m.header.to;
        }
        if (k >= config.endpoints || !peers[k].exists || m.header.from != k || m.header.to != self()) { ++counters.foreign; return; }
        if (parse == wire::Parse::version) {
            if (start_known) { ++counters.foreign; return; }
            for (unsigned j = 0; j < config.endpoints; ++j) // as for an identity mismatch: the peers learn the versions from a datagram of this side
                if (peers[j].exists) send_hello(j);
            send_hello(k);
            fail(Error::version, "endpoint " + std::to_string(k) + " speaks protocol version " + std::to_string(m.header.version) +
                                     ", this build speaks " + std::to_string(protocol_version), 0, static_cast<int>(k));
            return;
        }
        Peer& p = peers[k];
        if (m.header.to_epoch != 0 && m.header.to_epoch != config.nonce) { ++counters.foreign; return; } // for an earlier run of this program
        if (m.header.type != wire::Type::hello && (p.epoch == 0 || m.header.from_epoch != p.epoch)) { ++counters.foreign; return; }
        const std::uint64_t foreign_before = counters.foreign, malformed_before = counters.malformed;
        switch (m.header.type) {
            case wire::Type::hello: on_hello(k, m); break;
            case wire::Type::start: on_start(m); break;
            case wire::Type::input: on_input(k, m); break;
            case wire::Type::report: on_report(k, m); break;
            case wire::Type::hash: on_hash(k, m); break;
            case wire::Type::bye:
                if (!start_known) { // before the start a peer may leave and come back; one that stopped with an error has refused
                    if (m.bye.reason != 0 && refused[k] == 0) {
                        refused[k] = m.bye.error != 0 ? m.bye.error : 0xFF;
                        refused_at[k] = now;
                    }
                    reset_link(p);
                }
                else if (m.bye.reason == 0 && delivered_all(k)) p.gone = true; // it is done, and so is its part here: no failure
                else if (m.bye.reason == 0) fail(Error::left, "endpoint " + std::to_string(k) + " left the session", 0, static_cast<int>(k));
                else if (m.bye.error == static_cast<std::uint8_t>(Error::desync))
                    fail(Error::desync, "desync at frame " + std::to_string(m.bye.frame) + ": reported by endpoint " + std::to_string(k), m.bye.frame,
                         static_cast<int>(k));
                else fail(Error::left, "endpoint " + std::to_string(k) + " stopped with an error (code " + std::to_string(m.bye.error) + ")", 0,
                          static_cast<int>(k));
                break;
        }
        if (counters.foreign != foreign_before || counters.malformed != malformed_before) return; // rejected: not a sign of life
        // Heard again after a pause: whatever repair was sent meanwhile is probably lost, so the next one goes out at once.
        if (p.heard && now - p.last_heard > 2 * config.resend_interval_us) {
            p.repair_sent.fill(false);
            p.repair_now = true;
        }
        p.heard = true;
        p.last_heard = now;
        ++p.counters.datagrams_received;
        p.counters.bytes_received += size;
    }

    // A stopped endpoint (failed or closed) is still asked by a machine that was started late and is waiting for it. It
    // answers a hello with its own hello (the asker compares the identity for itself) and a goodbye that carries why it
    // stopped: the asker then stops too, with a message, instead of waiting for ever. At most once per hello interval and
    // three times per run of the asker: the answer is a hello too, and two stopped endpoints must not keep answering each other.
    void answer_stopped(unsigned k, const std::uint8_t* data, std::size_t size) noexcept {
        wire::Message m;
        if (wire::decode(data, size, m) != wire::Parse::ok || m.header.type != wire::Type::hello) return;
        if (k >= config.endpoints || !peers[k].exists || m.header.from != k || m.header.to != self() || error == Error::config) return;
        Peer& p = peers[k];
        if (p.answered_epoch != m.header.from_epoch) {
            p.answered_epoch = m.header.from_epoch;
            p.answers = 0;
        }
        if (now < p.next_hello || p.answers >= 3) return;
        ++p.answers;
        p.next_hello = now + config.hello_interval_us;
        p.epoch = m.header.from_epoch; // the asker's current run: the goodbye is addressed to it
        send_hello(k);
        wire::Message bye;
        bye.header.type = wire::Type::bye;
        bye.bye.reason = 1;
        bye.bye.error = static_cast<std::uint8_t>(error == Error::none ? Error::left : error);
        send(k, bye);
    }

    // ---- timers ---------------------------------------------------------------------------------------------------
    void run_timers() noexcept {
        if (!start_known) {
            for (unsigned k = 0; k < config.endpoints; ++k) {
                if (refused[k] == 0 || now - refused_at[k] < 2 * config.hello_interval_us) continue;
                const char* why = refused[k] == static_cast<std::uint8_t>(Error::identity) ? "an identity mismatch with another endpoint"
                                : refused[k] == static_cast<std::uint8_t>(Error::version) ? "another protocol version on another endpoint"
                                : "that its session is over";
                fail(Error::left, "endpoint " + std::to_string(k) + " refused the session before the start (it reported " + why + ")", 0,
                     static_cast<int>(k));
                return;
            }
            if (config.connect_timeout_us != 0) {
                // Before the start a peer is waited for as long as it answers: it may still be on its way to the point where it
                // can connect (a slower machine in the session's prologue). One that has not been heard for the connect timeout,
                // or not at all since this endpoint exists, ends the wait.
                std::string missing;
                for (unsigned k = 0; k < config.endpoints; ++k)
                    if (peers[k].exists && now - (peers[k].heard ? peers[k].last_heard : created) > config.connect_timeout_us)
                        missing += (missing.empty() ? "" : ", ") + std::to_string(k);
                if (!missing.empty()) {
                    fail(Error::timeout, "no start: endpoint " + missing + " has not answered for " + std::to_string(config.connect_timeout_us / 1000) + " ms");
                    return;
                }
            }
            state = linked_all() && app_ready ? State::ready : State::connecting;
            // Endpoint 0 announces the start once everybody is linked and ready.
            if (self() == 0 && state == State::ready) {
                // Every peer ready, and its run nonce unchanged for two hello intervals: a late hello of an earlier
                // run of a peer's program (still in the network while the new run is already known) cannot pass for it.
                bool all_ready = true;
                for (unsigned k = 0; k < config.endpoints; ++k)
                    if (peers[k].exists && (peers[k].their_state < 1 || now - peers[k].epoch_since < 2 * config.hello_interval_us)) all_ready = false;
                if (all_ready) {
                    start_time = now + config.start_delay_us;
                    start_known = true;
                    start_known_at = now;
                    state = State::starting;
                    for (auto& p : peers) p.next_start = now;
                }
            }
        }
        if (start_known && state == State::starting && now >= start_time) state = State::running;
        for (unsigned k = 0; k < config.endpoints && !stopped(); ++k) {
            Peer& p = peers[k];
            if (!p.exists || p.gone) continue;
            if (start_known) {
                const std::uint64_t since = p.heard ? std::max(p.last_heard, start_known_at) : start_known_at;
                if (now - since > config.timeout_us) {
                    fail(Error::timeout, "endpoint " + std::to_string(k) + " timed out (no datagram for " + std::to_string((now - since) / 1000) + " ms)", 0,
                         static_cast<int>(k));
                    return;
                }
            }
            if (state != State::running && now >= p.next_hello) {
                send_hello(k);
                p.next_hello = now + config.hello_interval_us;
            }
            if (self() == 0 && start_known && !p.start_acked && p.epoch != 0 && now >= p.next_start) {
                wire::Message m;
                m.header.type = wire::Type::start;
                const std::int64_t remaining = static_cast<std::int64_t>(start_time) - static_cast<std::int64_t>(now);
                m.start.remaining_us = static_cast<std::int32_t>(std::clamp<std::int64_t>(remaining, INT32_MIN, INT32_MAX));
                send(k, m);
                p.next_start = now + config.start_resend_us;
            }
            if (!start_known || p.epoch == 0) continue;
            const bool blocks_due = p.input_dirty || p.repair_now || (unacknowledged(p) && now - p.last_input_send >= config.resend_interval_us);
            if (blocks_due || (p.ack_dirty && (p.ack_urgent || now - p.ack_dirty_since >= config.ack_delay_us))) send_input(k, blocks_due);
            const bool report_due = now >= p.next_report;
            if (report_due) {
                send_report(k);
                p.next_report = now + config.report_interval_us;
            }
            if (have_hash && (p.hash_dirty || (report_due && p.their_hash_seen != newest_hash))) send_hash(k);
        }
    }
};

Endpoint::Endpoint(const Config& config, Link& link, Clock& clock) noexcept : impl_(new (std::nothrow) Impl(config, link, clock)) {
    if (impl_ == nullptr) return;
    Impl& s = *impl_;
    s.created = s.now = clock.now_us();
    const char* problem = nullptr;
    if (config.endpoints < 2 || config.endpoints > max_endpoints) problem = "endpoints must be 2..4";
    else if (config.self >= config.endpoints) problem = "self must be an endpoint index";
    else if (config.nonce == 0) problem = "nonce must not be 0";
    else if (config.redundancy < 1 || config.redundancy > max_redundancy) problem = "redundancy must be 1..32";
    else if (config.hash_interval < 1 || config.hash_interval > 255) problem = "hash_interval must be 1..255";
    else if (config.start_delay_us > 60'000'000) problem = "start_delay_us must be at most 60 s";
    else {
        unsigned owners = 0;
        for (const auto owner : config.port_owner) {
            if (owner != no_owner && (owner < 0 || static_cast<unsigned>(owner) >= config.endpoints)) problem = "port_owner must be an endpoint index or no_owner";
            else if (owner != no_owner) owners |= 1u << owner;
        }
        if (problem == nullptr && owners != (1u << config.endpoints) - 1) problem = "every endpoint must own at least one port";
    }
    if (problem != nullptr) {
        s.error = Error::config;
        s.message = std::string("invalid configuration: ") + problem;
        s.state = State::failed;
        return;
    }
    for (unsigned k = 0; k < config.endpoints; ++k) s.peers[k].exists = k != config.self;
}
Endpoint::~Endpoint() { delete impl_; }

void Endpoint::poll() noexcept {
    if (impl_ == nullptr) return;
    Impl& s = *impl_;
    s.now = s.clock.now_us();
    std::uint8_t buffer[max_datagram + 64];
    for (unsigned count = 0; count < max_receive_per_poll; ++count) {
        unsigned from = 0;
        const int size = s.link.receive(from, buffer, sizeof buffer);
        if (size <= 0) break;
        if (!s.stopped()) s.handle(from, buffer, static_cast<std::size_t>(size));
        else s.answer_stopped(from, buffer, static_cast<std::size_t>(size)); // a stopped endpoint drains the link and answers late askers
    }
    if (!s.stopped()) s.run_timers();
}

State Endpoint::state() const noexcept { return impl_ ? impl_->state : State::failed; }
Error Endpoint::error_code() const noexcept { return impl_ ? impl_->error : Error::config; }
const char* Endpoint::error() const noexcept { return impl_ ? impl_->message.c_str() : "out of memory"; }
void Endpoint::set_ready(bool ready) noexcept { if (impl_) impl_->app_ready = ready; }
bool Endpoint::start_known() const noexcept { return impl_ && impl_->start_known; }
std::uint64_t Endpoint::start_time_us() const noexcept { return impl_ ? impl_->start_time : 0; }
std::int64_t Endpoint::start_late_us() const noexcept { return impl_ ? impl_->start_late : 0; }
bool Endpoint::local_port(unsigned port) const noexcept { return impl_ && impl_->error != Error::config && impl_->mine(port); }
bool Endpoint::remote_port(unsigned port) const noexcept {
    return impl_ && impl_->error != Error::config && port < port_count && impl_->config.port_owner[port] != no_owner && !impl_->mine(port);
}
Counters Endpoint::counters() const noexcept { return impl_ ? impl_->counters : Counters{}; }
int Endpoint::error_endpoint() const noexcept { return impl_ ? impl_->failed_peer : -1; }
bool Endpoint::peer_identity(unsigned endpoint, std::array<std::uint8_t, identity_size>& out) const noexcept {
    if (impl_ == nullptr || endpoint >= max_endpoints || !impl_->peers[endpoint].exists || !impl_->peers[endpoint].have_identity) return false;
    out = impl_->peers[endpoint].their_identity;
    return true;
}
bool Endpoint::flushed() const noexcept {
    if (impl_ == nullptr) return false;
    const Impl& s = *impl_;
    for (unsigned k = 0; k < s.config.endpoints; ++k) {
        const Peer& p = s.peers[k];
        if (!p.exists || p.gone) continue;
        if (s.unacknowledged(p)) return false;
        if (s.have_hash && p.their_hash_seen != s.newest_hash) return false;
    }
    return true;
}

bool Endpoint::send_local(unsigned port, std::uint64_t frame, const PadInput& input) noexcept {
    if (impl_ == nullptr) return false;
    Impl& s = *impl_;
    if (s.stopped() || !s.start_known) return false;
    char text[200];
    if (!s.mine(port)) {
        std::snprintf(text, sizeof text, "send_local: port %u is not a local port", port);
        s.fail(Error::usage, text);
        return false;
    }
    LocalPort& lp = s.local[port];
    if (frame != lp.next || frame >= max_frame) {
        std::snprintf(text, sizeof text, "send_local: port %u got frame %llu, expected %u", port, static_cast<unsigned long long>(frame), lp.next);
        s.fail(Error::usage, text);
        return false;
    }
    if (lp.next - lp.base >= send_history) {
        unsigned slowest = 0;
        for (unsigned k = 0; k < s.config.endpoints; ++k)
            if (s.peers[k].exists && !s.peers[k].gone && s.peers[k].acked[port] == lp.base) slowest = k;
        std::snprintf(text, sizeof text, "endpoint %u has not acknowledged port %u beyond frame %u: the history of %u frames is full", slowest, port,
                      lp.base, send_history);
        s.fail(Error::backpressure, text, 0, static_cast<int>(slowest));
        return false;
    }
    lp.ring[lp.next % send_history] = input;
    s.note_produced(lp.next);
    ++lp.next;
    for (auto& p : s.peers) p.input_dirty = p.exists;
    return true;
}

bool Endpoint::next(unsigned port, std::uint64_t& frame, PadInput& input) noexcept {
    if (!remote_port(port)) return false;
    RemotePort& rp = impl_->remote[port];
    if (rp.next_deliver == rp.next_contig) return false;
    const std::size_t slot = rp.next_deliver % receive_window;
    frame = rp.next_deliver;
    input = rp.ring[slot];
    rp.present[slot] = false;
    ++rp.next_deliver;
    return true;
}

bool Endpoint::wants_hash(std::uint64_t frame) const noexcept {
    if (impl_ == nullptr || impl_->stopped() || frame >= max_frame || frame % impl_->config.hash_interval != 0) return false;
    return !impl_->have_hash || frame > impl_->newest_hash;
}
bool Endpoint::submit_hash(std::uint64_t frame, std::uint64_t hash) noexcept {
    if (impl_ == nullptr || impl_->stopped()) return false;
    Impl& s = *impl_;
    if (frame % s.config.hash_interval != 0) return true; // not an exchanged frame
    if (!wants_hash(frame)) return false;                 // not ascending
    const std::uint32_t at = static_cast<std::uint32_t>(frame);
    HashSlot& own = s.slot_of(s.hashes, at);
    if (own.valid) {
        // The table is full and the oldest hash is about to be forgotten. Every peer must have got at least that far by
        // now: a machine that keeps sending inputs but no hashes would otherwise switch the desync check off without a
        // word. A peer that left this one frame out but sent a later hash is not missing (a session may skip a frontier
        // it could not hash).
        for (unsigned k = 0; k < s.config.endpoints; ++k) {
            if (!s.peers[k].exists || s.peers[k].gone) continue;
            if (s.peers[k].have_hash && s.peers[k].newest_hash >= own.frame) continue;
            char text[200];
            std::snprintf(text, sizeof text, "endpoint %u sent no state hash for frame %u (%u hashes ago)", k, own.frame, hash_slots);
            s.fail(Error::timeout, text, 0, static_cast<int>(k));
            return false;
        }
    }
    own = {at, hash, true, false};
    s.newest_hash = at;
    s.have_hash = true;
    for (unsigned k = 0; k < s.config.endpoints && !s.stopped(); ++k) {
        if (!s.peers[k].exists) continue;
        s.peers[k].hash_dirty = true;
        s.compare(k, at);
    }
    return !s.stopped();
}

void Endpoint::close() noexcept {
    if (impl_ == nullptr || impl_->closed) return;
    Impl& s = *impl_;
    s.closed = true;
    if (s.state == State::failed) return; // a failed endpoint has said goodbye already
    s.send_bye(0, 3);
    s.state = State::closed;
    for (auto& p : s.peers) p.next_hello = s.now + s.config.hello_interval_us;
}

PeerStatus Endpoint::peer(unsigned k) const noexcept {
    PeerStatus status;
    if (impl_ == nullptr || k >= max_endpoints || !impl_->peers[k].exists) return status;
    const Impl& s = *impl_;
    const Peer& p = s.peers[k];
    status = p.counters;
    status.linked = s.linked(k);
    status.gone = p.gone;
    status.ready = p.their_state >= 1 || p.start_acked;
    status.started = p.start_acked;
    status.silent = p.heard && s.now - p.last_heard > s.config.silent_us;
    status.rtt_us = p.rtt;
    status.rtt_min_us = p.rtt_min;
    status.local_advantage = s.advantage(k);
    status.remote_advantage = p.remote_advantage;
    status.advantage_known = s.advantage_us(k, status.local_advantage_us) && p.remote_advantage_us != wire::no_advantage;
    status.remote_advantage_us = p.remote_advantage_us != wire::no_advantage ? p.remote_advantage_us : 0;
    status.last_heard_us = p.last_heard;
    status.hash_verified = p.hash_verified;
    status.hash_verified_frame = p.hash_verified_frame;
    return status;
}

} // namespace sk2::net
