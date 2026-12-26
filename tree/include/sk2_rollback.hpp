#pragma once

// Local rollback session (opt-in: SK2_ROLLBACK_SESSION=1 on top of SK2_FRAME_STEP=1 and SK2_CHECKPOINT=1). Rollback is for the
// multiplayer modes (2P/4P); a Story run has one human pad and never needs it.
//
// A session runs ticks in-process on the frame-step idle coordinator (a hook called at every settled frontier, see
// ultramodern/frame_step.hpp "session"). Every pad has its own arrival delay D[pad] (0..8): a pad with delay 0 is a LOCAL
// player (its input is known at tick t and is never predicted); a pad with delay > 0 is a REMOTE player whose input for
// frame f arrives at tick f + D[pad]. Per tick the session samples the true input of frame t, delivers the arrivals, predicts
// every unconfirmed remote pad ("repeat the last confirmed input of THAT pad"), saves the frontier into a slot ring, advances
// the frame, and when an arrival contradicts what was served it restores the ring slot of the oldest contradicted frame and
// re-simulates the frames hidden with the best-known input. Frame-level fields (fresh, present/connected masks, the pad
// errno bytes) are not player-owned: they are known locally for every frame and are never predicted. The input confirmed for
// ALL pads is written, in order, as an ordinary input tape, so a straight SK2_INPUT_REPLAY of it is the reference run.
//
// The Scheduler / Executor split follows GekkoNet's contract (per-player inputs in; Save / Load / Advance events out, the
// last advance of a tick is the visible one) so a GekkoNet-driven scheduler can replace LocalScheduler without touching the
// executor, the ring or the history. The scheduler is a generator (next_event) so that the outcome of one event (a refused
// save) can gate the next (the advance that needed it); a GekkoNet adapter buffers its events and ignores the outcomes.
//
// Two feeds deliver the confirmed inputs. LOOPBACK (above): everything is sampled on this machine and a remote pad's share is
// held back D[pad] ticks. NET (SK2_ROLLBACK_FEED=net): 2 to 4 game processes share one session over sk2::net (UDP). Every
// process owns some of the ports: it samples those, sends them and confirms them locally; the other processes' ports arrive
// from the transport whenever the network delivers them, and are predicted until then. A local INPUT DELAY d moves the local
// sample of tick t to frame t + d, so a remote input that takes up to d frames to arrive needs no prediction. Before tick 0
// the processes agree on an identity digest and a start instant; while running they compare a hash of the state at committed
// frontiers. See the README, "Net session".

#include "sk2_input.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sk2::net {
class Link;
class Clock;
class UdpLink;
struct LobbyStart;
}

namespace sk2::rollback {

using Frame = sk2::input::Frame;
constexpr unsigned pad_count = 4;
using Delays = std::array<unsigned, pad_count>;

// What a player owns of one frame: buttons and stick. Everything else in a Frame is frame-level.
struct PadInput {
    std::uint16_t buttons = 0;
    std::int8_t x = 0, y = 0;
    bool operator==(const PadInput&) const = default;
};
struct FrameFields {
    bool fresh = false;
    std::uint8_t present_mask = 0x0F, connected_mask = 0x0F;
    std::array<std::uint8_t, pad_count> error{};
};
inline PadInput pad_of(const Frame& frame, unsigned pad) { return {frame.pads[pad].buttons, frame.pads[pad].x, frame.pads[pad].y}; }
inline FrameFields fields_of(const Frame& frame) {
    FrameFields fields{frame.fresh, frame.present_mask, frame.connected_mask, {}};
    for (unsigned pad = 0; pad < pad_count; ++pad) fields.error[pad] = frame.pads[pad].error;
    return fields;
}
inline Frame frame_of(const FrameFields& fields, const std::array<PadInput, pad_count>& pads) {
    Frame frame;
    frame.fresh = fields.fresh;
    frame.present_mask = fields.present_mask;
    frame.connected_mask = fields.connected_mask;
    for (unsigned pad = 0; pad < pad_count; ++pad) {
        frame.pads[pad].buttons = pads[pad].buttons;
        frame.pads[pad].x = pads[pad].x;
        frame.pads[pad].y = pads[pad].y;
        frame.pads[pad].error = fields.error[pad];
    }
    return frame;
}

struct Event {
    enum class Kind : unsigned char { save, load, advance };
    Kind kind = Kind::save;
    std::uint64_t frame = 0;       // save/load: the frontier S_frame; advance: the record consumed (S_frame -> S_frame+1)
    bool rolling_back = false;     // advance: re-simulation after a load
    bool running_ahead = false;    // advance: an extra hidden step to catch up
    bool visible = false;          // advance: the one frame of the tick that is shown
    bool confirmed = false;        // advance: every pad's input is confirmed (nothing predicted)
    std::uint8_t predicted_mask = 0; // advance: the pads whose input is a prediction
    Frame inputs{};                // advance: what the guest is handed
};

// Where the true input of frame t comes from (sampled at tick t; remote pads' share is delivered D[pad] ticks later).
class InputSource {
public:
    virtual ~InputSource() = default;
    virtual bool sample(std::uint64_t tick, Frame& out) = 0; // false: exhausted (a scripted source past its last record)
    virtual std::uint64_t total() const noexcept = 0;        // records the source will ever produce; UINT64_MAX: unbounded
};

class ScriptedSource final : public InputSource {
public:
    explicit ScriptedSource(std::vector<Frame> frames) : frames_(std::move(frames)) {}
    bool sample(std::uint64_t tick, Frame& out) override {
        if (tick >= frames_.size()) return false;
        out = frames_[static_cast<std::size_t>(tick)];
        return true;
    }
    std::uint64_t total() const noexcept override { return frames_.size(); }
    const std::vector<Frame>& frames() const noexcept { return frames_; }
private:
    std::vector<Frame> frames_;
};

// ---- the live source (SK2_ROLLBACK_SOURCE=live) -------------------------------------------------------------------------
// The device layer (SDL, the frontend's bindings and player assignment, the UI's "a menu captures input") shares its locks with the
// thread that pumps the window's events and with the UI's draw, and a device that appears or disappears can hold them for more than
// a second. A tick must never wait for it. So the device layer is read by a PRODUCER, the thread that owns it (the frontend's main
// loop: pump_devices()), which publishes what it read on a board; a tick only copies the newest publication, in bounded time and
// without taking a lock. When the producer is held up the tick uses the snapshot it has: the inputs HOLD their last value, and once
// that snapshot is older than device_stale_ns every slot reads neutral, until the producer publishes again. The session keeps
// ticking either way, and counts both. (A source that is not `published` reads the devices on the tick itself, once per tick: the
// fixtures' fake devices.)

// What the producer reads: the current guest-unit state ({buttons, stick x, stick y}, the conversion the guest's own read applies)
// of the first `count` device SLOTS of this machine, in one call (one poll). False: no device layer (the slots are neutral). A slot is
// a device of a human port that lives on this machine; in loopback every human port is a slot and slot = port.
class DeviceSampler {
public:
    virtual ~DeviceSampler() = default;
    virtual bool sample(unsigned count, PadInput* out) noexcept = 0;
    virtual bool available() noexcept { return true; } // there is a device layer to read; must not touch a device or a lock
};
// The production sampler: ultramodern::input::sample_pads (L1).
std::unique_ptr<DeviceSampler> make_device_sampler();

// The frontend, reached only through function pointers (this file is also built into the fixtures). They may block: every one of
// them is called by the producer (for a source that is not `published`, by the tick, which is then its own producer). Any pointer may
// be null: `ready` null = always ready, `attached` null = always attached, `describe` null = no description, `captured` null =
// never, `request_assignment` null = nothing is requested.
struct DeviceHooks {
    void (*request_assignment)(unsigned slots) = nullptr;       // once, when the session enters `assigning`: bind `slots` devices to players
    bool (*ready)(unsigned slots, std::string& why) = nullptr;  // the binding is complete and nothing captures input; `why` says what is missing
    bool (*attached)(unsigned slot) = nullptr;                  // the slot's device is present now (false: it samples neutral)
    std::string (*describe)(unsigned slot) = nullptr;           // for the status: the device of a slot
    bool (*captured)() = nullptr;                               // a menu or dialog holds the input now (the sampler then reads neutral)
};
void set_device_hooks(const DeviceHooks* hooks) noexcept;      // before the session starts; the pointee must outlive it

constexpr std::uint64_t device_stale_ns = 250'000'000; // a snapshot older than this reads neutral
constexpr std::uint64_t device_slow_ns = 5'000'000;    // a device read, or a tick's sample step, longer than this is counted
constexpr std::uint64_t device_report_ns = 100'000'000; // a device read, or a pause of the reader, as long as this is said on the console

// One publication of the producer.
struct DeviceSnapshot {
    std::array<PadInput, pad_count> pad{}; // by slot, in guest units (neutral already when the UI holds the input)
    std::uint8_t attached = 0x0F;          // bit per slot: its device is present
    bool layer = false;                    // the device layer answered
    bool captured = false;                 // a menu or dialog held the input
    std::uint64_t sequence = 0;            // 1, 2, ...
    std::uint64_t time_ns = 0;             // when the read ended (the source's clock)
    std::uint64_t read_ns = 0;             // how long the read took
};
// Where the producer leaves its newest snapshot for the tick: two pages, each a sequence lock over atomics, written in turn; the
// reader copies the page that was completed last, which the producer does not touch again before it has completed the other one.
// publish() is for one producer at a time. read() never waits: it copies at most `attempts` times and gives up (busy) when every
// copy met a publication in flight, which leaves `out` untouched.
class DeviceBoard {
public:
    enum class Read { none, fresh, busy }; // none: nothing was published yet
    static constexpr unsigned attempts = 4;
    void publish(const DeviceSnapshot& snapshot) noexcept;
    Read read(DeviceSnapshot& out) const noexcept;
private:
    struct Page {
        std::atomic<std::uint64_t> version{0}; // odd while the page is being written
        std::array<std::atomic<std::uint32_t>, pad_count> pad{};
        std::atomic<std::uint32_t> flags{0};
        std::atomic<std::uint64_t> sequence{0}, time_ns{0}, read_ns{0};
    };
    std::array<Page, 2> page_;
    std::atomic<int> newest_{-1}; // the page completed last (-1: none)
};

// One sample of every local slot per tick, in the session hook on the idle guest (never during a tick's events, never while paused):
// the newest snapshot of the board at that moment. The frame-level fields are pure functions of the frame index so that every peer
// computes them without communication: fresh = tick != 0 (the guest's stale branch ignores the pads of tick 0, which are neutral
// too), present = connected = 0x0F, errno 0. A CPU port (>= players), a detached slot and a slot whose snapshot is stale sample
// neutral {0, 0, 0}: true inputs, recorded like any other.
class LiveSource final : public InputSource {
public:
    // How the last tick found the board, and the counters of both sides.
    enum class Found : std::uint8_t { fresh = 0, repeated = 1, stale = 2, none = 3 };
    struct Stats {
        bool published = false;
        std::uint64_t publications = 0, read_max_ns = 0, slow_reads = 0, gap_max_ns = 0; // the producer
        std::uint64_t age_ns = 0, age_max_ns = 0, repeated_ticks = 0, stale_ticks = 0, unpublished_ticks = 0, busy_reads = 0; // the ticks
        Found found = Found::none;
        bool captured = false;
    };
    // Loopback: every human port lives here; slot = port, ports 0..players-1. `published`: the devices are read by pump_devices() on
    // another thread (false: by the tick itself). `clock`: nanoseconds, for the snapshots' age (null: the session's clock).
    LiveSource(unsigned players, std::unique_ptr<DeviceSampler> sampler, const DeviceHooks* hooks, unsigned mutation = 0,
               bool published = false, std::uint64_t (*clock)() = nullptr)
        : sampler_(std::move(sampler)), hooks_(hooks), mutation_(mutation), published_(published), clock_(clock) {
        for (unsigned port = 0; port < players && port < pad_count; ++port) ports_.push_back(port);
    }
    // The net feed: the slots are the ports this machine owns, in port order (slot i is the device of ports[i]); every other
    // port samples neutral here and gets its input from its owner.
    LiveSource(std::vector<unsigned> ports, std::unique_ptr<DeviceSampler> sampler, const DeviceHooks* hooks, unsigned mutation = 0,
               bool published = false, std::uint64_t (*clock)() = nullptr)
        : ports_(std::move(ports)), sampler_(std::move(sampler)), hooks_(hooks), mutation_(mutation), published_(published), clock_(clock) {}
    bool sample(std::uint64_t tick, Frame& out) override;
    std::uint64_t total() const noexcept override { return UINT64_MAX; }
    unsigned players() const noexcept { return static_cast<unsigned>(ports_.size()); } // local slots
    int slot_of(unsigned port) const noexcept {
        for (std::size_t slot = 0; slot < ports_.size(); ++slot) if (ports_[slot] == port) return static_cast<int>(slot);
        return -1;
    }
    std::uint64_t polls() const noexcept { return polls_; }
    bool detached(unsigned port) const noexcept { return port < pad_count && detached_[port]; }
    std::uint64_t detached_ticks(unsigned port) const noexcept { return port < pad_count ? detached_ticks_[port] : 0; }
    bool no_device_layer() const noexcept { return no_layer_; }
    bool published() const noexcept { return published_; }
    Stats stats() const noexcept;

    // The producer: one read of the device layer, published. It blocks for as long as the device layer does.
    void produce() noexcept;
    // The tick's side of everything else the frontend is asked; with `published` none of them calls the frontend, they leave the
    // question for the producer and answer from what it found last.
    bool wants_assignment() const noexcept { return hooks_ && hooks_->request_assignment; }
    void request_assignment() noexcept;      // once, before tick 0
    bool ready(std::string& why);            // while `assigning`
    std::string describe(unsigned slot);
private:
    std::uint64_t clock() const noexcept;
    void refresh_texts(std::uint64_t now) noexcept; // the producer: `ready` and the descriptions, a few times a second

    std::vector<unsigned> ports_;          // by slot: the guest port
    std::unique_ptr<DeviceSampler> sampler_;
    const DeviceHooks* hooks_;
    unsigned mutation_;                    // tests only: 6 reads the next slot for every port; 7 samples twice per tick
    bool published_;
    std::uint64_t (*clock_)();
    DeviceBoard board_;
    // The tick's side.
    std::uint64_t polls_ = 0;
    bool no_layer_ = false;
    std::array<bool, pad_count> detached_{};
    std::array<std::uint64_t, pad_count> detached_ticks_{};
    DeviceSnapshot held_;                  // the newest snapshot a tick copied
    bool have_ = false;
    std::uint64_t used_sequence_ = 0;      // of the snapshot the last tick used
    std::uint64_t age_ns_ = 0, age_max_ns_ = 0, repeated_ticks_ = 0, stale_ticks_ = 0, unpublished_ticks_ = 0, busy_reads_ = 0;
    Found found_ = Found::none;
    std::array<std::string, pad_count> described_;
    std::string ready_why_seen_;
    // The producer's side (atomics: the tick reads them for the status).
    std::atomic<std::uint64_t> publications_{0}, read_max_ns_{0}, slow_reads_{0}, gap_max_ns_{0};
    std::uint64_t last_publication_ns_ = 0, texts_at_ns_ = 0;
    bool texts_done_ = false;
    std::atomic<bool> assignment_wanted_{false}, ready_wanted_{false};
    // What the producer found, for the tick: held only to copy a few strings, and the tick only ever tries the lock.
    std::mutex texts_lock_;
    bool ready_known_ = false, ready_ok_ = false;
    std::string ready_why_;
    std::array<std::string, pad_count> device_text_;
};
// The frontend's main loop, every pass (about once a millisecond), after it pumped the window's events: reads the devices of a
// live session that this module created (start()) and publishes them. Does nothing when there is no such session.
void pump_devices() noexcept;
// The frontend saw a controller arrive or leave (for the status; any thread).
void note_device_event(bool added) noexcept;

// What the exchange serves, by record index: the frame the guest was (or will be) handed and which of its pads were
// predictions. It is the FrameServer of Mode::session. Written on the idle guest before the permit, read by the main guest
// after it, and read by the scheduler to compare a served pad with its confirmation.
class History final : public sk2::input::FrameServer {
public:
    void set_total(std::uint64_t total) noexcept { total_ = total; }
    void set_served(std::uint64_t index, const Frame& frame, std::uint8_t predicted_mask);
    bool served(std::uint64_t index, Frame& out, std::uint8_t* predicted_mask = nullptr) const;
    Result serve(std::uint64_t index, Frame& out) noexcept override;
private:
    struct Entry { Frame frame{}; std::uint8_t predicted_mask = 0; bool set = false; };
    mutable std::mutex lock_;
    std::vector<Entry> entries_;
    std::uint64_t total_ = UINT64_MAX;
};

// What a scheduler may ask of the machine (implemented by the executor over the checkpoint ring).
class Host {
public:
    virtual ~Host() = default;
    virtual std::uint64_t head() const = 0;                              // frames simulated (the `completed` counter)
    virtual bool slot_valid(std::uint64_t frame) const = 0;              // a ring slot for exactly that frontier
    virtual bool can_restore(std::uint64_t frame, std::string& why) = 0; // read-only restore validation
};

class Scheduler {
public:
    virtual ~Scheduler() = default;
    // Frame-level fields of `frame`, known locally at tick `frame`, in order.
    virtual void add_frame_fields(std::uint64_t frame, const FrameFields& fields) = 0;
    // The local player's input of `frame` (known now, never predicted) / a remote player's confirmed input arriving. Per
    // pad, strictly in frame order.
    virtual void add_local_input(unsigned pad, std::uint64_t frame, const PadInput& input) = 0;
    virtual void add_confirmed(unsigned pad, std::uint64_t frame, const PadInput& input) = 0;
    virtual void begin_tick(std::uint64_t tick) = 0;
    virtual bool next_event(Event& out) = 0;                                   // false: the tick's events are exhausted
    virtual void event_result(const Event& event, bool ok, const std::string& why) = 0; // outcome of save/load
    virtual bool halted() const = 0;
    virtual const std::string& halt_reason() const = 0;
    virtual bool done() const = 0;                                             // every pad confirmed for every record, all simulated
    virtual std::uint64_t committed() const = 0;                               // frames [0, committed) are on the committed tape
};

struct Params {
    // per pad: 0 local, 1..8 remote arrival delay in ticks. The scheduler itself only tells 0 from non-zero: a pad with 0 is
    // never predicted, any other is. The net feed marks every remote port with 1 (its inputs arrive whenever they arrive).
    Delays delay{2, 2, 2, 2};
    // W: slots window (max delay..12). A frame with a predicted input is advanced only while it is less than W frames past
    // the oldest frame with an unconfirmed input: the ring slot of that frame is still there when its confirmation
    // arrives, and no rollback is deeper than W. (Loopback never gets near: there the distance is at most D - 1.)
    unsigned window = 8;
    std::uint64_t predict_from = 16; // frames before this are delay-only
    unsigned max_catchup = 2;      // extra hidden steps per tick while behind
    std::uint64_t total = UINT64_MAX;
    unsigned mutation = 0;         // tests only; 10: no window rule (frames are predicted however old the oldest unconfirmed one is)
    unsigned max_delay() const noexcept {
        unsigned most = 0;
        for (const auto value : delay) most = value > most ? value : most;
        return most;
    }
};

struct SchedulerCounters {
    std::uint64_t rollbacks = 0, resim_frames = 0, deep_rollbacks = 0, stalled_ticks = 0, catchup_steps = 0,
                  unsafe_steps = 0, ring_gaps = 0;
    std::array<std::uint64_t, pad_count> pad_mispredictions{}; // arrivals that contradicted what was served, per pad
    std::vector<std::uint64_t> depth_hist; // index = rollback depth (clamped to window), size window + 1
    std::uint64_t committed = 0;           // records on the committed tape (all pads confirmed)
};

class LocalScheduler final : public Scheduler {
public:
    LocalScheduler(const Params& params, Host& host, History& history);
    void add_frame_fields(std::uint64_t frame, const FrameFields& fields) override;
    void add_local_input(unsigned pad, std::uint64_t frame, const PadInput& input) override;
    void add_confirmed(unsigned pad, std::uint64_t frame, const PadInput& input) override;
    void begin_tick(std::uint64_t tick) override;
    bool next_event(Event& out) override;
    void event_result(const Event& event, bool ok, const std::string& why) override;
    bool halted() const override { return halted_; }
    const std::string& halt_reason() const override { return halt_reason_; }
    bool done() const override;
    std::uint64_t committed() const override { return committed_; }
    const SchedulerCounters& counters() const noexcept { return counters_; }
private:
    void confirm(unsigned pad, std::uint64_t frame, const PadInput& input, bool remote);
    void commit_ready();
    PadInput predict(unsigned pad) const; // repeat-last-confirmed of THAT pad
    Frame serve_frame(std::uint64_t frame, std::uint8_t& predicted_mask) const;
    std::uint64_t floor() const;          // the oldest frame with any pad unconfirmed
    bool predictable(std::uint64_t frame);
    void mark_visible();
    void halt(std::string reason);
    Params params_;
    Host& host_;
    History& history_;
    std::vector<FrameFields> fields_;                       // by frame
    std::vector<std::array<PadInput, pad_count>> truth_;    // by frame: the confirmed input of each confirmed pad
    std::array<std::uint64_t, pad_count> confirmed_{};      // per pad: frames [0, confirmed_[pad]) are confirmed
    std::vector<std::pair<unsigned, std::uint64_t>> arrivals_; // this tick's remote arrivals (pad, frame): checked at begin_tick
    std::vector<Event> plan_;
    std::size_t next_ = 0;
    std::uint64_t tick_ = 0, head_ = 0, mismatch_ = UINT64_MAX, committed_ = 0;
    bool floor_known_ = false, floor_ok_ = false, in_door_ = false, stalled_ = false, halted_ = false;
    std::string halt_reason_;
    SchedulerCounters counters_;
};

// ---- the session (executor, pacing, status) ----------------------------------------------------------------------------

struct Settings {
    Delays delay{2, 2, 2, 2};            // per pad arrival delay: 0 local player, 1..8 remote player
    unsigned window = 8;
    std::int64_t period_us = 33333;      // 0: unpaced
    std::uint64_t predict_from = 16;
    unsigned max_catchup = 2;
    bool start_paused = false;
    std::filesystem::path tape_out;      // the committed tape (required, created exclusively)
    std::filesystem::path source_tape;   // scripted source: an existing tape (empty with an installed source)
    bool live = false;                   // the live device source (SK2_ROLLBACK_SOURCE=live; needs `players`, a paced session)
    unsigned players = 0;                // live: ports 0..players-1 are human (2..4), the rest CPU ports (delay 0)
    bool assign_modal = true;            // live: bind devices with the frontend's assignment modal before tick 0 (false: mirror)
    std::filesystem::path log_path;      // SK2_ROLLBACK_LOG: the per-tick log (fresh path; empty: none)
    std::uint64_t ring_cap_mb = 0;       // 0: no cap; else the ring is refused at boot when (window + 1) slots exceed it
    // The first frames of the session, known in full to every machine: run before the session proper, unpaced, hidden and
    // muted, with every pad confirmed and without the network (include/sk2_prologue.hpp). "": none. "battle:N": the scripted
    // way to the Battle character select with N players; "battle+:N": the same with the game's own unlock code entered on
    // the title menu (every course, board and character); "frames:P" (tests): the tape source's own first P frames. Part of a
    // net session's identity. SK2_ROLLBACK_PROLOGUE.
    std::string prologue;
    // The net feed (SK2_ROLLBACK_FEED=net). `delay` is not used (install() marks the remote ports for the scheduler), the session is
    // paced (period_us > 0) and cannot be paused. With a tape source the local ports, the ports nobody owns and the frame-level
    // fields come from the tape and only the other endpoints' ports from the network (tests: every process holds the same tape).
    struct Net {
        bool enabled = false;
        std::string bind;                       // "a.b.c.d:port" of this endpoint
        std::vector<std::string> peers;         // every endpoint's "a.b.c.d:port" in endpoint order; the own entry is not used
        unsigned self = 0;                      // this endpoint's index
        std::array<int, pad_count> port_owner{-1, -1, -1, -1}; // per port: the owning endpoint, -1 nobody (a CPU or unused port)
        unsigned input_delay = 1;               // d: the local sample of tick t is the input of frame t + d (0..8), equal on every endpoint
        unsigned hash_every = 30;               // K: the state is hashed and compared at frontiers that are multiples of K (1..255)
        std::uint64_t timeout_ms = 10000;       // a silent peer is given up after this long
        std::uint64_t linger_ms = 3000;         // a tape-source session waits this long at its end for the peers' last acknowledgements
        // Identity: do not compare the executable. From a lobby whose members are different builds (LobbyStart::any_build:
        // nobody sets anything), or SK2_INPUT_ALLOW_BUILD_DIFFERENCE on every machine of a session without a lobby.
        bool any_build = false;
        // Before the start: 0 waits for the other endpoints for ever (a person starts them by hand), else the session
        // halts when no start was agreed within this long (SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS; a lobby start sets it).
        std::uint64_t connect_timeout_ms = 0;
        // SK2_ROLLBACK_NET_IMPAIR: what this endpoint sends is delayed by delay + [0, jitter] and lost with the given probability.
        bool impair = false;
        std::uint64_t impair_delay_us = 0, impair_jitter_us = 0, impair_seed = 1;
        double impair_loss = 0;
        // Relay (include/sk2_net_relay.hpp): the pairs of endpoints that talk through endpoint 0, as "1-2,1-3"; empty: every pair
        // talks directly. Equal on every endpoint (part of the identity). SK2_ROLLBACK_NET_ROUTES, or a lobby's START.
        std::string routes;
        // The number in the relay's envelopes: equal on every endpoint of the session and nowhere else. A lobby gives its
        // session nonce (SK2_ROLLBACK_NET_RELAY_SESSION in the written environment); 0: derived from the routes.
        std::uint32_t relay_session = 0;
        // Test hook SK2_NET_TEST_BLOCK: bit k set = this endpoint sends nothing directly to endpoint k and takes nothing
        // directly from it, as if the two machines had no network path to each other.
        unsigned test_block = 0;
        // A relay server (include/sk2_net_room.hpp), from a lobby in a room only: `server` is the server's "a.b.c.d:port" as
        // THIS machine reaches it (not part of the identity: the owner uses 127.0.0.1, the others the public address). Then
        // `routes` are the pairs that talk through the server (any pair, endpoint 0 too) and the identity says "server";
        // `server_token` is this member's token there and `server_slot[k]` the room slot of endpoint k. Empty: no server.
        std::string server;
        std::uint32_t server_token = 0;
        std::array<std::uint8_t, pad_count> server_slot{0, 1, 2, 3};
        bool operator==(const Net&) const = default;
    } net;
    unsigned max_delay() const noexcept {
        unsigned most = 0;
        for (const auto value : delay) most = value > most ? value : most;
        return most;
    }
    bool operator==(const Settings&) const = default;
};

// Hooks for the fixtures only. Null in production.
struct TestHooks {
    std::uint64_t (*now_ns)() = nullptr;                       // a fake clock: the session never sleeps on real time
    void (*advance_ns)(std::uint64_t) = nullptr;               // move the fake clock forward
    std::uint64_t (*event_cost_ns)(const Event&) = nullptr;    // fake work charged to the clock after each event
    void (*before_event)(const Event&) = nullptr;              // before the executor performs the event
    void (*on_frontier)(std::uint64_t completed) = nullptr;    // at every distinct frontier the hook sees
    void (*on_tick)(std::uint64_t tick, std::uint64_t start_ns) = nullptr; // a tick starts (after pacing)
    // 1: never correct a misprediction (no Load); 2: re-serve the stale prediction in the resimulation; 4: swap the
    // confirmations of pads 1 and 2; 5: predict a pad from another pad's history. (The ring's own mutation is separate.)
    // Net feed: 8: time sync never stretches a tick; 9: a state hash is submitted at the first visit of its frontier, before
    // the inputs below it are confirmed; 10: the scheduler's window rule is off.
    unsigned mutation = 0;
    // Net feed. The link the endpoint uses instead of the session's own UDP socket, or a wrapper around that socket (the
    // fixture's impairment layer): called once with the socket's link and the session clock, returns the link to use.
    sk2::net::Link* (*net_link)(sk2::net::Link& udp, sk2::net::Clock& clock) = nullptr;
    double net_timer_scale = 0; // 0: unchanged; else every transport timer is multiplied by it (short ticks need short timers)
};

struct Status {
    bool enabled = false;
    std::string state = "off";        // off|boot|assigning|connecting|starting|running|paused|done|halted|stopped
    std::string source = "";          // tape|live
    std::string feed = "loopback";    // loopback|net
    Delays delay{};
    unsigned window = 0;
    std::int64_t period_us = 0;
    std::uint64_t tick = 0, head = 0, committed_through = 0, in_flight_predicted = 0;
    std::uint64_t rollbacks = 0, resim_frames = 0, hidden_frames = 0, visible_frames = 0, checkpoints = 0,
                  checkpoint_refusals = 0, restores = 0, restore_refusals = 0, deep_rollbacks = 0, stalled_ticks = 0,
                  catchup_steps = 0, deadline_misses = 0, deadline_resets = 0, ring_regrows = 0, ring_invalidations = 0,
                  ring_gaps = 0, unsafe_steps = 0, committed_records = 0;
    std::array<std::uint64_t, pad_count> pad_mispredictions{};
    std::vector<std::uint64_t> depth_hist;
    std::string last_refusal, error;
    // While `halted`: the class of `error`, for a frontend that tells the player in plain words (include/sk2_session_notice.hpp).
    // left | peer_error | peer_refused | timeout | desync | identity | version | start (refused before it began: a bind
    // failure, a wrong tape, ...) | internal. `error_endpoint`: the endpoint it is about, -1: none.
    std::string error_kind;
    int error_endpoint = -1;
    // The prologue (Settings::prologue): its id, its length P, whether frame P is reached, and the state digest there
    // (the fields a session and its straight replay agree in; equal on every machine of a session).
    std::string prologue;
    std::uint64_t prologue_frames = 0, prologue_hash = 0;
    bool prologue_done = false, prologue_hashed = false;
    bool uncorrectable = false, committed_ok = true;
    // Live source only (source == "live"): the human count, the assignment mode and one entry per port.
    struct PortStatus {
        std::string role = "cpu";        // local | remote | cpu
        unsigned delay = 0;
        bool attached = true;            // a local slot's device is present (a remote or cpu port: true)
        std::uint64_t detached_ticks = 0;
        std::string device;              // the frontend's description of the slot (may be empty)
    };
    unsigned players = 0;
    std::string assign;                  // "modal" | "mirror" | ""
    std::string assign_wait;             // while `assigning`: what the frontend still lacks
    std::array<PortStatus, pad_count> ports{};
    // The device board of a live source (additive): what the producer published and how the ticks found it.
    struct DeviceStatus {
        bool published = false;              // another thread reads the devices (false: the tick reads them itself)
        std::uint64_t publications = 0;      // snapshots published
        std::uint64_t read_max_us = 0, slow_reads = 0; // the producer's device read: the longest, and how many took more than 5 ms
        std::uint64_t gap_max_us = 0;        // the longest time between two publications
        std::string found = "none";          // the last tick's snapshot: fresh | repeated | stale | none
        std::uint64_t age_us = 0, age_max_us = 0;      // its age, and the oldest snapshot a tick used as it was
        std::uint64_t repeated_ticks = 0;    // ticks that found no newer snapshot than the tick before: the inputs held their value
        std::uint64_t stale_ticks = 0;       // ticks whose snapshot was older than 250 ms: every slot read neutral
        std::uint64_t unpublished_ticks = 0; // ticks before the first publication (neutral)
        std::uint64_t busy_reads = 0;        // reads that met a publication in flight every time (the tick kept what it had)
        bool captured = false;               // a menu or dialog holds the input (the slots read neutral)
        std::uint64_t sample_max_us = 0, slow_samples = 0; // the tick's sample step: the longest, and how many took more than 5 ms
        std::uint64_t added = 0, removed = 0;          // controllers the frontend saw arrive and leave
    } devices;
    std::uint64_t log_ticks = 0;         // lines written to the per-tick log
    double work_median_ms = 0, work_p95_ms = 0, work_max_ms = 0, work_last_ms = 0;
    // Time on the idle guest by kind of work, from the session clock: `n` operations, their total and the slowest. A ring save, the
    // read-only restore check (can_restore: once per tick that predicts and once per correction candidate), a restore, a hidden and a
    // visible frame (the guest frame and the coordinator's settle; RT64 renders a visible frame concurrently and is not in it).
    struct OpCost {
        std::uint64_t n = 0, total_ns = 0, max_ns = 0;
        void add(std::uint64_t ns) noexcept { ++n; total_ns += ns; if (ns > max_ns) max_ns = ns; }
    };
    OpCost cost_save, cost_dry_run, cost_restore, cost_hidden, cost_visible;
    // The net feed (feed == "net").
    struct NetPeer {
        bool exists = false, linked = false, ready = false, started = false, silent = false;
        bool gone = false;                             // a finite session: it finished first and said goodbye
        std::uint32_t rtt_us = 0, rtt_min_us = 0;      // smoothed and minimum round trip; 0: no sample yet
        std::int32_t local_advantage = 0, remote_advantage = 0; // frames sent minus newest frame held, here and as the peer reported it
        // In time (net::PeerStatus): how long after this machine's own frame f the peer's frame f arrives, here and as the
        // peer reported it; (local - remote) / 2 is how far this machine's tick clock is ahead. Valid when advantage_known.
        bool advantage_known = false;
        std::int32_t local_advantage_us = 0, remote_advantage_us = 0;
        bool lag_known = false;
        std::int64_t lag_last = 0, lag_max = 0;        // the tick a remote frame arrived in minus that frame: last arrival and the latest ever
        std::uint64_t datagrams_sent = 0, datagrams_received = 0, bytes_sent = 0, bytes_received = 0, send_failures = 0,
                      frames_new = 0, frames_duplicate = 0, frames_out_of_window = 0, repair_blocks = 0, repair_frames = 0,
                      hashes_compared = 0;
        bool hash_verified = false;
        std::uint64_t hash_verified_frame = 0;         // the newest frontier whose hash was compared equal with this peer
        std::string address;                           // where this endpoint is expected (SK2_ROLLBACK_NET_PEERS)
        // Datagrams from that address that name another sender or addressee than this session expects, and the last
        // one's header: both games started with the same endpoint index, or with different address lists.
        std::uint64_t misaddressed = 0;
        unsigned misaddressed_from = 0, misaddressed_to = 0;
        bool via_host = false;                         // this pair talks through the relay: endpoint 0, or the relay server (Net::server)
    };
    struct Net {
        std::string transport;            // connecting|ready|starting|running|failed|closed
        std::string bind;
        unsigned self = 0, endpoints = 0, input_delay = 0, hash_every = 0;
        std::array<int, pad_count> port_owner{-1, -1, -1, -1};
        std::int64_t start_late_us = 0;   // > 0: the start announcement arrived after the agreed instant
        double lead = 0;                  // frames this machine runs ahead of the peer it is furthest ahead of (smoothed)
        std::uint64_t stretched_ticks = 0, stretch_total_us = 0; // time sync: ticks made longer, and by how much in total
        std::uint64_t held_ticks = 0;     // ticks repeated because the simulation could not follow (a peer's inputs were missing)
        std::uint64_t hashes_taken = 0, hashes_submitted = 0, hashes_skipped = 0;
        bool hash_submitted = false;
        std::uint64_t hash_submitted_frame = 0;
        OpCost cost_hash;                 // one state hash
        std::uint64_t malformed = 0, foreign = 0; // datagrams the transport rejected
        std::uint64_t strangers = 0;      // datagrams from an address that is no endpoint of this session (part of `foreign`)
        std::string stranger;             // the last such address
        bool impaired = false;
        std::uint64_t impair_sent = 0, impair_lost = 0;
        // Relay through the host: the session's routes ("-": none), and what this endpoint's relay link did. `forwarding`: this
        // is the host and its forwarding thread runs.
        std::string routes;
        bool relay = false, forwarding = false;
        std::uint64_t relay_wrapped = 0, relay_unwrapped = 0, relay_forwarded = 0, relay_forwarded_bytes = 0, relay_refused = 0, relay_stray = 0,
                      relay_blocked = 0, relay_queue_dropped = 0, relay_wakeups = 0;
        unsigned relay_queue_high = 0;
        // A relay server carries the relayed pairs instead of endpoint 0 ("a.b.c.d:port"; empty: none). `server_closed`: the
        // server said that the room is gone.
        std::string server;
        std::uint64_t server_closed = 0;
        bool any_build = false; // the session does not compare the executable (Settings::Net::any_build)
        std::array<NetPeer, 4> peers{};
    } net;
};

// "N" (all four pads) or "d0,d1,d2,d3", each 0..8. Returns false and sets `error` otherwise.
bool parse_delays(const std::string& text, Delays& out, std::string& error);

// Environment: validates SK2_ROLLBACK_* and installs the idle hook. No-op without SK2_ROLLBACK_SESSION. Throws
// std::runtime_error ("rollback session refused: ...") for any violated precondition. Before runtime threads start.
// SK2_ROLLBACK_SOURCE=lobby (netplay mode) installs nothing yet: the frontend's lobby calls configure() when the players
// have agreed on a session, before it starts the game.
void start();
bool requested() noexcept; // SK2_ROLLBACK_SESSION is set (valid or not): the input boot must not start record/replay
// The Settings the environment `get` describes (get(name): the value or null), by the rules of start() but without touching
// the process: nothing is installed. False: no session is asked for. `lobby`: the source is `lobby`, `settings` is untouched.
// start() is this function on the process environment followed by install; a lobby builds an equal Settings in code.
bool settings_from(const std::function<const char*(const char*)>& get, Settings& settings, bool& lobby);
bool awaiting_configuration() noexcept;   // start() saw SK2_ROLLBACK_SOURCE=lobby and configure() has not been called
void configure(const Settings& settings); // installs that session; throws like start(). Before the game is started.
// A lobby's session (sk2_net_lobby.hpp): the Settings of endpoint `self` for the START every member received. The run's
// files go to `run_folder` (session.tape, session.log); `local_port` is the port the lobby's socket is bound to. A live
// session, unless `test_tape` is given: then the local ports are fed from that tape after the prologue (tests).
// `room` (a lobby in a room of a relay server): the server's address as this machine reaches it, this member's token and
// the room slot of every endpoint; the routes of START are then pairs through the server.
struct RoomSeat {
    std::string server;
    std::uint32_t token = 0;
    std::array<std::uint8_t, pad_count> slot{0, 1, 2, 3};
};
// The text a strict session compares as "the executable": the fingerprint of the program file and the project version. A
// lobby reports a digest of the same text (net::lobby_build_of), so that it calls two programs one build exactly when a
// strict session would.
std::string executable_item(const std::string& build_hash, const std::string& build_version);
Settings settings_for_lobby(const net::LobbyStart& start, unsigned self, std::uint16_t local_port, const std::filesystem::path& run_folder,
                            const std::filesystem::path& test_tape = {}, const RoomSeat* room = nullptr);
// The SK2_ROLLBACK_* variables that describe the same session to start(): settings_from() of them equals
// settings_for_lobby(). Written beside the run's files, so that a lobby session can be repeated from a command line.
std::vector<std::pair<std::string, std::string>> lobby_environment(const net::LobbyStart& start, unsigned self, std::uint16_t local_port,
                                                                  const std::filesystem::path& run_folder, const std::filesystem::path& test_tape = {});
// The lobby's socket, for the session to use instead of binding its own: already bound, and the address the peers know.
// Before the game is started; the session sets the peer table from Settings::net::peers.
void adopt_link(std::unique_ptr<net::UdpLink> link) noexcept;
// The first input exchange of the run: loads the scripted source (or starts the live one), starts the committed tape and
// Mode::session. False with `error` set on any failure (the caller aborts the run).
bool begin(const sk2::input::Identity& identity, std::uint16_t start_tick, bool allow_build_difference, std::string& error);
// Fixtures: the same without the environment.
void install(const Settings& settings, std::unique_ptr<InputSource> source, const TestHooks* hooks);
bool begin_installed(const sk2::input::Identity& identity, std::uint16_t start_tick, std::string& error);
// After every guest has been joined: commits the unconfirmed truths and stops ticking. Idempotent.
void finalize() noexcept;
// A session that is refused before it begins (the address cannot be bound, the tape does not fit, ...) normally ends the
// program at once with the reason on stderr. A frontend that can show the reason asks for it to be held instead: with a
// live source the session then stays `halted` with the reason (error_kind "start", no tape) until the player quits.
void set_hold_refusal(bool hold) noexcept;
bool hold_refusal(const std::string& error); // true: held (the caller must not abort); false: abort as before

bool active() noexcept;            // a session is installed (the control file's step/checkpoint/restore are refused)
Status status();
void request_pause() noexcept;     // honoured at the next tick boundary
void request_resume() noexcept;

} // namespace sk2::rollback
