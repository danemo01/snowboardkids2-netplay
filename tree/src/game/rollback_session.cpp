#include "sk2_rollback.hpp"
#include "sk2_audio_reserve.hpp"
#include "sk2_net.hpp"
#include "sk2_net_impair.hpp"
#include "sk2_session_pins.hpp"
#include "sk2_spectate.hpp"
#include "sk2_view.hpp"
#include "sk2_prologue.hpp"
#include "sk2_net_lobby.hpp"
#include "sk2_net_relay.hpp"
#include "sk2_net_room.hpp"
#include "sk2_line_writer.hpp"
#include "sk2_slow_calls.hpp"

#include "ultramodern/checkpoint.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/input.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <limits>
#include <map>
#include <random>
#include <stdexcept>
#include <string_view>

namespace sk2::rollback {
namespace {
namespace step = ultramodern::frame_step;
namespace ring = ultramodern::checkpoint::ring;

constexpr unsigned max_delay = 8, max_window = 12;
constexpr std::int64_t max_period_us = 1'000'000;
constexpr std::size_t work_samples = 1024;
} // namespace

// ---- History ---------------------------------------------------------------------------------------------------------

void History::set_served(std::uint64_t index, const Frame& frame, std::uint8_t predicted_mask) {
    std::lock_guard guard(lock_);
    if (index >= entries_.size()) entries_.resize(static_cast<std::size_t>(index) + 1);
    entries_[static_cast<std::size_t>(index)] = Entry{frame, predicted_mask, true};
}

bool History::served(std::uint64_t index, Frame& out, std::uint8_t* predicted_mask) const {
    std::lock_guard guard(lock_);
    if (index >= entries_.size() || !entries_[static_cast<std::size_t>(index)].set) return false;
    out = entries_[static_cast<std::size_t>(index)].frame;
    if (predicted_mask) *predicted_mask = entries_[static_cast<std::size_t>(index)].predicted_mask;
    return true;
}

History::Result History::serve(std::uint64_t index, Frame& out) noexcept {
    std::lock_guard guard(lock_);
    if (index < entries_.size() && entries_[static_cast<std::size_t>(index)].set) {
        out = entries_[static_cast<std::size_t>(index)].frame;
        return Result::ready;
    }
    return index >= total_ ? Result::finished : Result::missing;
}

// ---- delays ----------------------------------------------------------------------------------------------------------

bool parse_delays(const std::string& text, Delays& out, std::string& error) {
    std::vector<unsigned> values;
    std::size_t at = 0;
    for (;;) {
        const auto comma = text.find(',', at);
        const std::string part = text.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        if (part.empty() || part.size() > 1 || part[0] < '0' || part[0] > '9') {
            error = "a delay must be a single digit 0.." + std::to_string(max_delay);
            return false;
        }
        const unsigned value = static_cast<unsigned>(part[0] - '0');
        if (value > max_delay) {
            error = "a delay must be 0.." + std::to_string(max_delay);
            return false;
        }
        values.push_back(value);
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    if (values.size() == 1) {
        out.fill(values[0]);
        return true;
    }
    if (values.size() != pad_count) {
        error = "give one delay for all pads or exactly four (d0,d1,d2,d3)";
        return false;
    }
    for (unsigned pad = 0; pad < pad_count; ++pad) out[pad] = values[pad];
    return true;
}

// ---- LocalScheduler -----------------------------------------------------------------------------------------------------

LocalScheduler::LocalScheduler(const Params& params, Host& host, History& history)
    : params_(params), host_(host), history_(history) {
    counters_.depth_hist.assign(params.window + 1, 0);
    history_.set_total(params.total);
}

void LocalScheduler::halt(std::string reason) {
    if (halted_) return;
    halted_ = true;
    halt_reason_ = std::move(reason);
    plan_.clear();
    next_ = 0;
}

void LocalScheduler::add_frame_fields(std::uint64_t frame, const FrameFields& fields) {
    if (frame != fields_.size()) {
        halt("frame fields of frame " + std::to_string(frame) + " arrived out of order");
        return;
    }
    fields_.push_back(fields);
}

void LocalScheduler::confirm(unsigned pad, std::uint64_t frame, const PadInput& input, bool remote) {
    if (pad >= pad_count) { halt("input for pad " + std::to_string(pad) + ": there are four pads"); return; }
    if (frame != confirmed_[pad]) {
        halt("input of pad " + std::to_string(pad) + " for frame " + std::to_string(frame) + " arrived out of order (expected " +
             std::to_string(confirmed_[pad]) + ")");
        return;
    }
    if (frame >= truth_.size()) truth_.resize(static_cast<std::size_t>(frame) + 1);
    truth_[static_cast<std::size_t>(frame)][pad] = input;
    ++confirmed_[pad];
    if (remote) arrivals_.emplace_back(pad, frame);
}

void LocalScheduler::add_local_input(unsigned pad, std::uint64_t frame, const PadInput& input) { confirm(pad, frame, input, false); }
void LocalScheduler::add_confirmed(unsigned pad, std::uint64_t frame, const PadInput& input) { confirm(pad, frame, input, true); }

PadInput LocalScheduler::predict(unsigned pad) const {
    // repeat-last-confirmed of THAT pad; neutral before its first confirmation. (Mutation 5: of another pad.)
    const unsigned source = params_.mutation == 5 ? (pad + 1) % pad_count : pad;
    if (confirmed_[source] == 0) return {};
    return truth_[static_cast<std::size_t>(confirmed_[source] - 1)][source];
}

// The frame the guest is handed for `frame`: every confirmed pad as confirmed, every other pad predicted; the frame-level
// fields exactly as the local side knows them.
Frame LocalScheduler::serve_frame(std::uint64_t frame, std::uint8_t& predicted_mask) const {
    std::array<PadInput, pad_count> pads;
    predicted_mask = 0;
    for (unsigned pad = 0; pad < pad_count; ++pad) {
        if (frame < confirmed_[pad]) {
            pads[pad] = truth_[static_cast<std::size_t>(frame)][pad];
        } else {
            pads[pad] = predict(pad);
            predicted_mask |= static_cast<std::uint8_t>(1u << pad);
        }
    }
    return frame_of(fields_[static_cast<std::size_t>(frame)], pads);
}

std::uint64_t LocalScheduler::floor() const { return *std::min_element(confirmed_.begin(), confirmed_.end()); }

void LocalScheduler::commit_ready() {
    // The committed tape gets frame n once ALL pads of n are confirmed, in order.
    while (committed_ < floor() && committed_ < fields_.size()) {
        const auto frame = static_cast<std::size_t>(committed_);
        if (!sk2::input::session_commit(frame_of(fields_[frame], truth_[frame]))) {
            halt("committed tape write failed: " + std::string(sk2::input::error()));
            return;
        }
        ++committed_;
        ++counters_.committed;
    }
}

bool LocalScheduler::predictable(std::uint64_t frame) {
    // Local players are never predicted.
    for (unsigned pad = 0; pad < pad_count; ++pad)
        if (frame >= confirmed_[pad] && params_.delay[pad] == 0) return false;
    if (frame < params_.predict_from) return false;
    const std::uint64_t oldest = floor(); // the oldest frame with an unconfirmed pad
    // The window rule. Saving frontier f overwrites the ring slot of f - (W + 1), and a confirmation for `oldest` may still
    // contradict what was served: its slot must be there then, and the rollback must not be deeper than W.
    if (frame - oldest >= params_.window && params_.mutation != 10) return false;
    if (oldest >= head_) return true;     // nothing predicted yet: its slot is saved first, and a refused save blocks the advance
    if (!floor_known_) {
        floor_known_ = true;
        std::string why;
        const bool valid = host_.slot_valid(oldest);
        floor_ok_ = valid && host_.can_restore(oldest, why);
        if (valid && !floor_ok_) { // a door: unconfirmed frames were simulated and their restore point is no longer restorable
            if (!in_door_) counters_.unsafe_steps += head_ - oldest;
            in_door_ = true;
        } else if (floor_ok_) {
            in_door_ = false;
        }
    }
    return floor_ok_;
}

void LocalScheduler::mark_visible() {
    // Of the forward advances only the last is shown; the others are catch-up steps.
    std::size_t last = plan_.size();
    for (std::size_t i = plan_.size(); i-- > 0;)
        if (plan_[i].kind == Event::Kind::advance && !plan_[i].rolling_back) { last = i; break; }
    for (std::size_t i = 0; i < plan_.size(); ++i) {
        if (plan_[i].kind != Event::Kind::advance || plan_[i].rolling_back) continue;
        plan_[i].visible = i == last;
        plan_[i].running_ahead = i != last;
    }
}

void LocalScheduler::begin_tick(std::uint64_t tick) {
    tick_ = tick;
    plan_.clear();
    next_ = 0;
    stalled_ = false;
    mismatch_ = UINT64_MAX;
    floor_known_ = false;
    head_ = host_.head();
    if (halted_) { arrivals_.clear(); return; }

    // Arrivals: a remote pad's confirmation that contradicts what was served is a misprediction of THAT pad.
    for (const auto& [pad, frame] : arrivals_) {
        Frame served;
        if (frame < head_ && history_.served(frame, served) &&
            !(pad_of(served, pad) == truth_[static_cast<std::size_t>(frame)][pad])) {
            ++counters_.pad_mispredictions[pad];
            mismatch_ = std::min(mismatch_, frame); // the rollback target is the oldest contradicted frame
        }
    }
    arrivals_.clear();
    commit_ready();
    if (halted_) return;
    if (params_.mutation == 1) mismatch_ = UINT64_MAX; // test mutation: corrections are never made

    if (mismatch_ != UINT64_MAX) {
        const std::uint64_t m = mismatch_;
        std::uint64_t slot = UINT64_MAX;
        bool saw_valid = false;
        std::string refused;
        for (std::uint64_t candidate = m + 1; candidate-- > 0;) {
            if (head_ - candidate > params_.window) break;
            if (!host_.slot_valid(candidate)) continue;
            saw_valid = true;
            std::string why;
            if (host_.can_restore(candidate, why)) { slot = candidate; break; }
            refused = why;
        }
        if (slot == UINT64_MAX) {
            halt(saw_valid ? "uncorrectable misprediction at frame " + std::to_string(m) + ": restore refused: " + refused
                           : "no restorable slot within window " + std::to_string(params_.window) + " for frame " + std::to_string(m));
            return;
        }
        Event load;
        load.kind = Event::Kind::load;
        load.frame = slot;
        plan_.push_back(load);
        for (std::uint64_t frame = slot; frame < head_; ++frame) {
            if (frame > slot) {
                Event save;
                save.kind = Event::Kind::save;
                save.frame = frame;
                save.rolling_back = true;
                plan_.push_back(save);
            }
            Event advance;
            advance.kind = Event::Kind::advance;
            advance.frame = frame;
            advance.rolling_back = true;
            std::uint8_t mask = 0;
            advance.inputs = serve_frame(frame, mask);
            if (params_.mutation == 2) { // test mutation: the stale prediction is re-served
                Frame old;
                std::uint8_t old_mask = 0;
                if (history_.served(frame, old, &old_mask)) { advance.inputs = old; mask = old_mask; }
            }
            advance.predicted_mask = mask;
            advance.confirmed = mask == 0;
            plan_.push_back(advance);
        }
        const std::uint64_t depth = head_ - slot;
        ++counters_.rollbacks;
        counters_.resim_frames += depth;
        ++counters_.depth_hist[static_cast<std::size_t>(std::min<std::uint64_t>(depth, params_.window))];
        if (slot < m) ++counters_.deep_rollbacks;
    }

    const std::uint64_t limit = std::min<std::uint64_t>(tick + 1, params_.total);
    const unsigned budget = 1 + params_.max_catchup;
    unsigned steps = 0;
    const bool ring_used = params_.max_delay() > 0;
    for (std::uint64_t frame = head_; frame < limit && steps < budget; ++frame, ++steps) {
        if (frame >= fields_.size()) break; // the frame-level fields of an unsampled frame do not exist (source exhausted)
        const bool all_confirmed = frame < floor();
        if (!all_confirmed && !predictable(frame)) { stalled_ = true; break; }
        if (ring_used) {
            Event save;
            save.kind = Event::Kind::save;
            save.frame = frame;
            plan_.push_back(save);
        }
        Event advance;
        advance.kind = Event::Kind::advance;
        advance.frame = frame;
        advance.inputs = serve_frame(frame, advance.predicted_mask);
        advance.confirmed = advance.predicted_mask == 0;
        plan_.push_back(advance);
    }
    if (steps > 1) counters_.catchup_steps += steps - 1;
    mark_visible();
    if (stalled_) ++counters_.stalled_ticks;
}

bool LocalScheduler::next_event(Event& out) {
    if (halted_ || next_ >= plan_.size()) return false;
    out = plan_[next_++];
    return true;
}

void LocalScheduler::event_result(const Event& event, bool ok, const std::string& why) {
    if (ok) return;
    if (event.kind == Event::Kind::load) {
        halt("uncorrectable misprediction at frame " + std::to_string(mismatch_) + ": restore refused: " + why);
        return;
    }
    if (event.kind != Event::Kind::save) return;
    if (event.rolling_back) { // the re-save of a resimulated frontier failed: that slot stays invalid (a ring gap)
        ++counters_.ring_gaps;
        return;
    }
    // A refused forward save: the advance it protects may not run unless every input in it is confirmed.
    if (next_ < plan_.size() && plan_[next_].kind == Event::Kind::advance && plan_[next_].frame == event.frame &&
        plan_[next_].predicted_mask != 0) {
        plan_.resize(next_);
        if (!stalled_) { stalled_ = true; ++counters_.stalled_ticks; }
        mark_visible();
    }
}

bool LocalScheduler::done() const {
    if (params_.total == UINT64_MAX || host_.head() != params_.total) return false;
    for (const auto count : confirmed_) if (count != params_.total) return false;
    return true;
}

// ---- the session -----------------------------------------------------------------------------------------------------

namespace {
using Clock = std::chrono::steady_clock;
namespace net = sk2::net;

constexpr std::int64_t net_wait_ns = 2'000'000;      // the transport is polled at least this often while the session waits
constexpr double sync_threshold = 0.1;               // frames (3.3 ms): a smaller lead is left alone
constexpr double sync_smoothing = 4.0;               // ticks: the lead is an exponential average over about this many
constexpr double sync_gain = 1.0 / 32.0;             // a tick is stretched by lead * gain periods ...
constexpr double sync_lead_cap = 4.0;                // ... of at most this lead: never more than 1/8 of a period

class RingHost final : public Host {
public:
    std::uint8_t* rdram = nullptr;
    std::uint64_t head() const override { return step::counters_get().completed; }
    bool slot_valid(std::uint64_t frame) const override { return ring::valid(frame); }
    bool can_restore(std::uint64_t frame, std::string& why) override; // measured: defined after the session state
};

enum class State : unsigned char { off, boot, assigning, prologue, connecting, starting, running, paused, done, halted, stopped };
const char* state_name(State state) noexcept {
    switch (state) {
    case State::off: return "off";
    case State::boot: return "boot";
    case State::assigning: return "assigning";
    case State::prologue: return "prologue";
    case State::connecting: return "connecting";
    case State::starting: return "starting";
    case State::running: return "running";
    case State::paused: return "paused";
    case State::done: return "done";
    case State::halted: return "halted";
    case State::stopped: return "stopped";
    }
    return "off";
}
const char* transport_name(net::State state) noexcept {
    switch (state) {
    case net::State::connecting: return "connecting";
    case net::State::ready: return "ready";
    case net::State::starting: return "starting";
    case net::State::running: return "running";
    case net::State::failed: return "failed";
    case net::State::closed: return "closed";
    }
    return "closed";
}

std::uint64_t now_ns();
// The transport reads the session's clock: one notion of time for the tick deadlines, the start instant and the timers.
class SessionClock final : public net::Clock {
public:
    std::uint64_t now_us() noexcept override { return now_ns() / 1000; }
};

// The net feed. Created on the main guest at the first input exchange (the idle guest is parked), then used on the idle guest
// only, and once more by finalize() after every guest has been joined: the transport is single-threaded.
struct NetRun {
    bool enabled = false;
    unsigned endpoints = 0;
    SessionClock clock;
    // The links, from the socket up: the socket, the diagnostic impairment (SK2_ROLLBACK_NET_IMPAIR), a fixture's own layer
    // (TestHooks::net_link), the relay (a session with routes, or with the test block) with the host's forwarding thread, the
    // endpoint. Declared in that order: what uses a link goes before it.
    std::unique_ptr<net::UdpLink> udp;
    std::unique_ptr<net::ImpairedLink> impaired;
    net::Link* link = nullptr;
    net::Routes routes;
    std::unique_ptr<net::RelayLink> relay;
    std::unique_ptr<net::RelayPump> relay_pump;
    std::unique_ptr<net::RoomSessionLink> room; // instead of `relay`: the relayed pairs go through a relay server (Settings::Net::server)
    std::unique_ptr<net::Endpoint> endpoint;
    std::array<std::uint8_t, net::identity_size> identity{};
    bool forwarding = false;  // this is the host of a session with routes: its forwarding thread was started
    bool ready_sent = false;
    bool closed = false;      // goodbye was said (the end, a halt, or the quit)
    std::uint64_t status_at_ns = 0;
    std::uint64_t local_next = 0;                              // frames [0, local_next) of the local ports are sampled, sent and confirmed
    std::array<std::uint64_t, pad_count> remote_next{};        // per remote port: frames delivered to the scheduler
    // Time sync.
    bool sync_pending = true;                                  // once per tick
    double lead = 0;
    std::uint64_t stretched_ticks = 0, stretch_total_ns = 0, tick_stretch_ns = 0, held_ticks = 0;
    bool tick_held = false;
    // State hashes: the value of the last visit of every hash frontier that is not submitted yet.
    std::map<std::uint64_t, std::uint64_t> visits;
    std::uint64_t hash_next = 0, hashes_taken = 0, hashes_submitted = 0, hashes_skipped = 0, hash_submitted_frame = 0;
    bool hash_submitted = false;
    Status::OpCost cost_hash;
    // Arrivals: the tick a remote frame was delivered in minus that frame (> 0: it came after the frame was simulated).
    std::array<bool, net::max_endpoints> lag_known{};
    std::array<std::int64_t, net::max_endpoints> lag_last{}, lag_max{};
    bool tick_lag_known = false;
    std::int64_t tick_lag = 0;
    std::uint64_t finish_since_ns = 0;                         // a tape-source session: complete since then, waiting for the peers
};

struct Session {
    bool installed = false, begun = false, finalized = false;
    Settings settings;
    TestHooks hooks_copy;
    const TestHooks* hooks = nullptr;
    std::unique_ptr<InputSource> source;
    std::vector<Frame> sampled;       // the true frame of every sampled tick (the remote pads' share arrives later)
    History history;
    RingHost host;
    std::unique_ptr<LocalScheduler> scheduler;
    State state = State::off;
    std::atomic<bool> pause_requested{false}, resume_requested{false};
    // Tick bookkeeping (idle guest only).
    bool in_tick = false, base_set = false, expect_valid = false;
    std::uint64_t tick = 0, tick_start_ns = 0, base_ns = 0, expect_completed = 0, last_frontier = UINT64_MAX;
    // The prologue (Settings::prologue): frames [0, prologue_frames) are known in full before the session starts. `script`
    // holds them for a scripted id; empty: the source's own first frames. The hash is the state digest at frontier P.
    std::uint64_t prologue_frames = 0, prologue_hash = 0;
    std::vector<Frame> script;
    bool prologue_done = false, prologue_hashed = false;
    std::uint64_t ticks_run = 0;      // tick bodies finished (equal to `tick` unless the net feed repeated one)
    std::vector<std::uint64_t> work_ns;
    std::size_t work_next = 0;
    std::uint64_t work_last_ns = 0;
    // The live source and the per-tick log.
    const DeviceHooks* device_hooks = nullptr;
    LiveSource* live = nullptr;                // the installed source when it is the live one
    spectate::Controls spectator;
    std::atomic<LiveSource*> pump{nullptr};    // the same, once another thread may read its devices (pump_devices)
    std::atomic<std::uint64_t> devices_added{0}, devices_removed{0};
    std::uint64_t sample_max_ns = 0, slow_samples = 0; // the tick's sample step
    std::string assign_wait;
    // SK2_ROLLBACK_LOG. The tick thread composes a line (log_line) and hands it over; a thread of its own writes the file
    // (include/sk2_line_writer.hpp): a slow disk must never cost a tick.
    std::FILE* log = nullptr;
    std::unique_ptr<sk2::LineWriter> log_writer;
    std::string log_line;
    std::uint64_t log_ticks = 0;
    std::uint64_t tick_late_ns = 0, tick_sample_ns = 0;                                  // this tick
    std::uint64_t tick_resim0 = 0, tick_hidden0 = 0, tick_stalled0 = 0, tick_misses0 = 0; // counters at the start of this tick
    std::uint64_t tail_ns = 0;      // the last tick's time after its work was measured (net submit, its log line, the status snapshot)
    std::uint64_t timing_write0 = 0; // step::timing::write_ns() when the last log line was written
    std::uint64_t advance_start_ns = 0;   // a frame was granted at this clock reading (0: none pending); it ends at the next hook entry
    bool advance_visible = false;
    // Counters.
    std::uint64_t hidden_frames = 0, visible_frames = 0, checkpoints = 0, checkpoint_refusals = 0, restores = 0,
                  restore_refusals = 0, deadline_misses = 0, deadline_resets = 0;
    std::string last_refusal, error;
    bool uncorrectable = false;
    std::string error_kind;
    int error_endpoint = -1;
    bool hold_refusal = false;
    bool awaiting = false; // start() saw SK2_ROLLBACK_SOURCE=lobby: configure() installs the session later
    std::unique_ptr<net::UdpLink> adopted_link; // a lobby's socket, used by net_begin() instead of a new one
    Status::OpCost cost_save, cost_dry_run, cost_restore, cost_hidden, cost_visible;
    NetRun net;
    std::mutex status_lock;
    Status status;
};
Session S;

std::uint64_t now_ns() {
    if (S.hooks && S.hooks->now_ns) return S.hooks->now_ns();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now().time_since_epoch()).count());
}
// The wall clock, for the log only: milliseconds since 1970 (UTC), so that a tick can be matched with what else happened on the
// machine at that moment (the system's event log, the other player's log).
std::uint64_t wall_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}
// "14:03:27.512 (wall_ms 1764727407512)": the wall clock, for a console line that is matched with the system's event log.
std::string wall_text() {
    const std::uint64_t now = wall_ms();
    const std::time_t seconds = static_cast<std::time_t>(now / 1000);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    char text[64];
    std::snprintf(text, sizeof text, "%02d:%02d:%02d.%03d (wall_ms %llu)", local.tm_hour, local.tm_min, local.tm_sec, static_cast<int>(now % 1000),
                  static_cast<unsigned long long>(now));
    return text;
}
// The sample step of a tick is a copy of a few words. Should it ever take long again, the status says so.
void note_sample(std::uint64_t ns) {
    S.tick_sample_ns = ns;
    S.sample_max_ns = std::max(S.sample_max_ns, ns);
    if (ns > device_slow_ns) ++S.slow_samples;
}
// How long the session waits between two looks at the transport. A fixture with short ticks shortens it like the transport's own
// timers (TestHooks::net_timer_scale), so that it stays the same fraction of a tick: the time sync measures arrivals with it.
std::int64_t net_wait() {
    if (!S.hooks || S.hooks->net_timer_scale <= 0) return net_wait_ns;
    return std::max<std::int64_t>(100'000, static_cast<std::int64_t>(static_cast<double>(net_wait_ns) * S.hooks->net_timer_scale));
}

double ms(std::uint64_t ns) { return static_cast<double>(ns) / 1e6; }

bool RingHost::can_restore(std::uint64_t frame, std::string& why) {
    const auto start = now_ns();
    const bool ok = ring::can_restore(rdram, frame, why);
    S.cost_dry_run.add(now_ns() - start);
    return ok;
}

void publish_net(Status::Net& out) {
    const auto& cfg = S.settings.net;
    const auto& N = S.net;
    out.bind = cfg.bind;
    for (unsigned k = 0; k < N.endpoints && k < out.peers.size() && k < cfg.peers.size(); ++k)
        if (k != cfg.self) { out.peers[k].exists = true; out.peers[k].address = cfg.peers[k]; out.peers[k].via_host = N.routes.relayed(cfg.self, k); }
    // The socket's and the impairment layer's own counters: with the host's forwarding thread they are read while it stands still.
    std::uint64_t socket_foreign = 0;
    const auto read_links = [&] {
        if (N.udp) { out.strangers = socket_foreign = N.udp->foreign(); out.stranger = N.udp->last_stranger(); }
        if (N.impaired) {
            out.impaired = true;
            out.impair_sent = N.impaired->sent;
            out.impair_lost = N.impaired->lost;
        }
    };
    if (N.relay) N.relay->locked(read_links);
    else read_links();
    out.routes = net::to_text(N.routes, N.endpoints);
    out.server = cfg.server;
    out.any_build = cfg.any_build;
    if (N.room) {
        const net::RoomSessionCounters room = N.room->counters();
        out.relay = true;
        out.relay_wrapped = room.wrapped;
        out.relay_unwrapped = room.unwrapped;
        out.relay_refused = room.refused;
        out.relay_stray = room.stray_direct;
        out.relay_blocked = room.blocked;
        out.server_closed = room.server_closed;
    }
    if (N.relay) {
        const net::RelayCounters relay = N.relay->counters();
        out.relay = true;
        out.forwarding = N.forwarding;
        out.relay_wrapped = relay.wrapped;
        out.relay_unwrapped = relay.unwrapped;
        out.relay_forwarded = relay.forwarded;
        out.relay_forwarded_bytes = relay.forwarded_bytes;
        out.relay_refused = relay.refused;
        out.relay_stray = relay.stray_direct;
        out.relay_blocked = relay.blocked;
        out.relay_queue_dropped = relay.queue_dropped;
        out.relay_queue_high = relay.queue_high;
        out.relay_wakeups = N.relay_pump ? N.relay_pump->wakeups() : 0;
    }
    out.self = cfg.self;
    out.endpoints = N.endpoints;
    out.input_delay = cfg.input_delay;
    out.hash_every = cfg.hash_every;
    out.port_owner = cfg.port_owner;
    out.lead = N.lead;
    out.stretched_ticks = N.stretched_ticks;
    out.stretch_total_us = N.stretch_total_ns / 1000;
    out.held_ticks = N.held_ticks;
    out.hashes_taken = N.hashes_taken;
    out.hashes_submitted = N.hashes_submitted;
    out.hashes_skipped = N.hashes_skipped;
    out.hash_submitted = N.hash_submitted;
    out.hash_submitted_frame = N.hash_submitted_frame;
    out.cost_hash = N.cost_hash;
    // (the impairment layer's counters: read above)
    if (!N.endpoint) return;
    const auto& endpoint = *N.endpoint;
    out.transport = transport_name(endpoint.state());
    out.start_late_us = endpoint.start_known() ? endpoint.start_late_us() : 0;
    const auto rejected = endpoint.counters();
    out.malformed = rejected.malformed;
    out.foreign = rejected.foreign + socket_foreign;
    for (unsigned k = 0; k < N.endpoints && k < out.peers.size(); ++k) {
        if (k == cfg.self) continue;
        const auto peer = endpoint.peer(k);
        auto& entry = out.peers[k];
        entry.exists = true;
        entry.linked = peer.linked;
        entry.ready = peer.ready;
        entry.started = peer.started;
        entry.silent = peer.silent;
        entry.gone = peer.gone;
        entry.rtt_us = peer.rtt_us;
        entry.rtt_min_us = peer.rtt_min_us;
        entry.local_advantage = peer.local_advantage;
        entry.remote_advantage = peer.remote_advantage;
        entry.advantage_known = peer.advantage_known;
        entry.local_advantage_us = peer.local_advantage_us;
        entry.remote_advantage_us = peer.remote_advantage_us;
        entry.lag_known = N.lag_known[k];
        entry.lag_last = N.lag_last[k];
        entry.lag_max = N.lag_max[k];
        entry.datagrams_sent = peer.datagrams_sent;
        entry.datagrams_received = peer.datagrams_received;
        entry.bytes_sent = peer.bytes_sent;
        entry.bytes_received = peer.bytes_received;
        entry.send_failures = peer.send_failures;
        entry.frames_new = peer.input_frames_new;
        entry.frames_duplicate = peer.input_frames_duplicate;
        entry.frames_out_of_window = peer.input_frames_out_of_window;
        entry.repair_blocks = peer.repair_blocks_sent;
        entry.repair_frames = peer.repair_frames_sent;
        entry.hashes_compared = peer.hashes_compared;
        entry.hash_verified = peer.hash_verified;
        entry.hash_verified_frame = peer.hash_verified_frame + S.prologue_frames; // the transport counts from the end of the prologue
        entry.misaddressed = peer.misaddressed;
        entry.misaddressed_from = peer.misaddressed_from;
        entry.misaddressed_to = peer.misaddressed_to;
    }
}

void publish_status() {
    Status out;
    out.enabled = S.installed;
    out.state = state_name(S.state);
    out.source = S.settings.live ? "live" : "tape";
    out.feed = S.net.enabled ? "net" : "loopback";
    out.delay = S.settings.delay;
    out.window = S.settings.window;
    out.period_us = S.settings.period_us;
    out.tick = S.tick;
    out.head = S.begun ? step::counters_get().completed : 0;
    out.hidden_frames = S.hidden_frames;
    out.visible_frames = S.visible_frames;
    out.checkpoints = S.checkpoints;
    out.checkpoint_refusals = S.checkpoint_refusals;
    out.restores = S.restores;
    out.deadline_misses = S.deadline_misses;
    out.deadline_resets = S.deadline_resets;
    out.last_refusal = S.last_refusal;
    out.error = S.error;
    out.prologue = S.settings.prologue;
    out.prologue_frames = S.prologue_frames;
    out.prologue_done = S.prologue_done;
    out.prologue_hashed = S.prologue_hashed;
    out.prologue_hash = S.prologue_hash;
    out.error_kind = S.state == State::halted ? S.error_kind : std::string{};
    out.error_endpoint = S.state == State::halted ? S.error_endpoint : -1;
    out.uncorrectable = S.uncorrectable;
    if (S.scheduler) {
        const auto& c = S.scheduler->counters();
        out.rollbacks = c.rollbacks;
        out.resim_frames = c.resim_frames;
        out.deep_rollbacks = c.deep_rollbacks;
        out.stalled_ticks = c.stalled_ticks;
        out.catchup_steps = c.catchup_steps;
        out.ring_gaps = c.ring_gaps;
        out.unsafe_steps = c.unsafe_steps;
        out.pad_mispredictions = c.pad_mispredictions;
        out.depth_hist = c.depth_hist;
        out.committed_through = c.committed ? c.committed - 1 : 0;
        out.in_flight_predicted = out.head > c.committed ? out.head - c.committed : 0;
        out.committed_ok = c.unsafe_steps == 0 && !S.uncorrectable;
    }
    out.restore_refusals = S.restore_refusals;
    out.cost_save = S.cost_save; out.cost_dry_run = S.cost_dry_run; out.cost_restore = S.cost_restore;
    out.cost_hidden = S.cost_hidden; out.cost_visible = S.cost_visible;
    out.log_ticks = S.log_ticks;
    if (S.live) { // the live source: who owns which port, and whether its device is there
        out.players = S.settings.players;
        out.assign = S.settings.assign_modal ? "modal" : "mirror";
        out.assign_wait = S.assign_wait;
        for (unsigned port = 0; port < pad_count; ++port) {
            auto& entry = out.ports[port];
            const int slot = S.live->slot_of(port);
            entry.delay = S.settings.delay[port];
            if (S.net.enabled) entry.role = S.settings.net.port_owner[port] < 0 ? "cpu" : slot >= 0 ? "local" : "remote";
            else entry.role = port >= S.settings.players ? "cpu" : S.settings.delay[port] == 0 ? "local" : "remote";
            entry.attached = !S.live->detached(port);
            entry.detached_ticks = S.live->detached_ticks(port);
            if (slot >= 0) entry.device = S.live->describe(static_cast<unsigned>(slot));
        }
        static const char* const found_names[] = {"fresh", "repeated", "stale", "none"};
        const auto devices = S.live->stats();
        auto& d = out.devices;
        d.published = devices.published;
        d.publications = devices.publications;
        d.read_max_us = devices.read_max_ns / 1000;
        d.slow_reads = devices.slow_reads;
        d.gap_max_us = devices.gap_max_ns / 1000;
        d.found = found_names[static_cast<unsigned>(devices.found) & 3u];
        d.age_us = devices.age_ns / 1000;
        d.age_max_us = devices.age_max_ns / 1000;
        d.repeated_ticks = devices.repeated_ticks;
        d.stale_ticks = devices.stale_ticks;
        d.unpublished_ticks = devices.unpublished_ticks;
        d.busy_reads = devices.busy_reads;
        d.captured = devices.captured;
        d.sample_max_us = S.sample_max_ns / 1000;
        d.slow_samples = S.slow_samples;
        d.added = S.devices_added.load(std::memory_order_relaxed);
        d.removed = S.devices_removed.load(std::memory_order_relaxed);
    }
    if (S.net.enabled) publish_net(out.net);
    if (ring::configured()) {
        const auto stats = ring::stats();
        out.ring_regrows = stats.regrows;
        out.ring_invalidations = stats.invalidations;
    }
    out.committed_records = sk2::input::session_committed();
    if (!S.work_ns.empty()) {
        std::vector<std::uint64_t> sorted = S.work_ns;
        std::sort(sorted.begin(), sorted.end());
        out.work_median_ms = ms(sorted[sorted.size() / 2]);
        out.work_p95_ms = ms(sorted[std::min(sorted.size() - 1, sorted.size() * 95 / 100)]);
        out.work_max_ms = ms(sorted.back());
        out.work_last_ms = ms(S.work_last_ns);
    }
    std::lock_guard guard(S.status_lock);
    S.status = std::move(out);
}

void set_state(State state) {
    S.state = state;
    publish_status();
}

// Goodbye to every peer, once. After a failure of the transport itself this sends nothing: it has said why already. What the
// diagnostic impairment layer still holds back (the goodbye, or the failure's reason) is sent now: nothing polls it afterwards.
void net_close() {
    if (!S.net.endpoint || S.net.closed) return;
    S.net.closed = true;
    S.net.endpoint->close();
    if (S.net.impaired) {
        if (S.net.relay) S.net.relay->locked([] { S.net.impaired->flush(); });
        else S.net.impaired->flush();
    }
}

void halt_session(const std::string& reason, bool uncorrectable) {
    if (S.state == State::halted) return;
    S.error = reason;
    if (S.error_kind.empty()) S.error_kind = "internal";
    S.uncorrectable = S.uncorrectable || uncorrectable;
    S.in_tick = false;
    net_close(); // a session ends for everybody: the peers stop with "endpoint N left the session" (or with the transport's own cause)
    set_state(State::halted);
}

// The state after the devices are bound (or when there is nothing to bind): the prologue first when there is one.
State after_prologue() { return S.net.enabled ? State::connecting : S.settings.start_paused ? State::paused : State::running; }
State first_state() { return S.prologue_frames != 0 && !S.prologue_done ? State::prologue : after_prologue(); }

void boot(std::uint8_t* rdram) {
    if (S.settings.max_delay() > 0) {
        std::string why;
        if (!ring::configure(rdram, static_cast<std::size_t>(S.settings.window) + 1, S.settings.ring_cap_mb << 20, why)) {
            halt_session("rollback ring refused: " + why, false);
            return;
        }
    }
    // A live session binds its devices to players first (the frontend's modal), once, before tick 0; nothing runs and nothing is
    // sampled until the frontend reports ready. Without a frontend hook there is nothing to wait for. One local player (a net
    // session) needs no binding: the frontend stays in its single-player mode, where every device drives that player.
    if (S.live && S.settings.assign_modal && S.live->wants_assignment() && S.live->players() >= 2) {
        S.live->request_assignment();
        set_state(State::assigning);
        return;
    }
    set_state(first_state());
}

// ---- the net feed ----------------------------------------------------------------------------------------------------------
// What must be equal on every endpoint, as eight 4-byte item hashes, so that a mismatch can be named. (The endpoint count, the
// port map and the hash interval are compared, and named, by the transport itself.)
constexpr unsigned identity_items = 8;
const char* const identity_item_text[identity_items] = {
    "the session version differs (another build of the net session)",
    "the ROM differs",
    "the initial save differs",
    "the mods differ",
    "the executable differs (a lobby allows different builds by itself when the games report them; without a lobby, "
    "SK2_INPUT_ALLOW_BUILD_DIFFERENCE=1 on every machine allows another build)",
    "the session pins differ (SK2_SESSION_ASPECT, SK2_SESSION_HUD_ASPECT, SK2_SESSION_2P_SPLIT)",
    "the tick period, the input delay, the input source kind, the boot tick or the prologue differs (SK2_ROLLBACK_PERIOD_US, SK2_ROLLBACK_INPUT_DELAY, SK2_ROLLBACK_SOURCE, SK2_ROLLBACK_PROLOGUE)",
    "the rollback window or the routes differ (SK2_ROLLBACK_WINDOW, SK2_ROLLBACK_NET_ROUTES: which players talk through the host or through the server)",
};
std::array<std::uint8_t, net::identity_size> net_identity(const sk2::input::Identity& identity, std::uint16_t start_tick) {
    const auto& cfg = S.settings.net;
    const std::string items[identity_items] = {
        "sk2-net-session/1 transport " + std::to_string(net::protocol_version),
        "rom " + identity.rom_hash,
        "save " + identity.initial_save_hash + " " + std::to_string(identity.initial_save_size),
        "mods " + identity.mods_hash,
        cfg.any_build ? std::string("any-build") : executable_item(identity.build_hash, identity.build_version),
        "pins " + sk2::session_pins::aspect_text() + " " + sk2::session_pins::hud_text() + " " + sk2::session_pins::split_text(),
        "period " + std::to_string(S.settings.period_us) + " delay " + std::to_string(cfg.input_delay) + (S.live ? " live" : " tape") +
            " boot " + std::to_string(start_tick) + " frames " + (S.source->total() == UINT64_MAX ? std::string("unbounded") : std::to_string(S.source->total())) +
            (S.settings.prologue.empty() ? std::string() : " prologue " + S.settings.prologue),
        // The routes are part of the identity, and whether a relay server carries them; the server's address is not.
        "window " + std::to_string(S.settings.window) + (cfg.routes.empty() ? std::string() : (cfg.server.empty() ? " routes " : " routes server ") + cfg.routes),
    };
    std::array<std::uint8_t, net::identity_size> out{};
    for (unsigned item = 0; item < identity_items; ++item) {
        std::uint32_t hash = 2166136261u; // FNV-1a
        for (const unsigned char byte : items[item]) { hash ^= byte; hash *= 16777619u; }
        for (unsigned byte = 0; byte < 4; ++byte) out[item * 4 + byte] = static_cast<std::uint8_t>(hash >> (8 * byte));
    }
    return out;
}

// The transport's failure, for the user. An identity mismatch says which item differs when the peer's digest is known.
std::string net_error_text() {
    const auto& endpoint = *S.net.endpoint;
    std::string text = endpoint.error();
    // The transport counts frames from the end of the prologue; a tape and the logs count from the first frame.
    if (S.prologue_frames != 0 && endpoint.error_code() == net::Error::desync)
        text += " (counted from the end of the prologue: add " + std::to_string(S.prologue_frames) + " for the frame on the tape)";
    const int culprit = endpoint.error_endpoint();
    std::array<std::uint8_t, net::identity_size> theirs{};
    if (endpoint.error_code() == net::Error::identity && culprit >= 0 && endpoint.peer_identity(static_cast<unsigned>(culprit), theirs) &&
        theirs != S.net.identity) {
        text = "identity mismatch with endpoint " + std::to_string(culprit) + ": ";
        bool first = true;
        for (unsigned item = 0; item < identity_items; ++item) {
            if (std::equal(theirs.begin() + item * 4, theirs.begin() + item * 4 + 4, S.net.identity.begin() + item * 4)) continue;
            text += std::string(first ? "" : "; ") + identity_item_text[item];
            first = false;
        }
    }
    return "net session: " + text;
}

std::vector<unsigned> net_local_ports() {
    std::vector<unsigned> ports;
    for (unsigned port = 0; port < pad_count; ++port)
        if (S.settings.net.port_owner[port] == static_cast<int>(S.settings.net.self)) ports.push_back(port);
    return ports;
}

// The socket and the endpoint. False with `error` set: the address cannot be bound, or the configuration is refused.
bool net_begin(const sk2::input::Identity& identity, std::uint16_t start_tick, std::string& error) {
    auto& N = S.net;
    const auto& cfg = S.settings.net;
    std::string why;
    if (S.adopted_link) { // a lobby's socket: it is bound and the peers know it at this port
        N.udp = std::move(S.adopted_link);
    } else {
        N.udp = std::make_unique<net::UdpLink>();
        if (!N.udp->open(cfg.bind.c_str(), why)) {
            error = "net session: " + why;
            return false;
        }
    }
    for (unsigned k = 0; k < N.endpoints; ++k) {
        if (k == cfg.self) continue;
        if (!N.udp->set_peer(k, cfg.peers[k].c_str(), why)) {
            error = "net session: endpoint " + std::to_string(k) + ": " + why;
            return false;
        }
    }
    if (!cfg.server.empty() && !N.udp->set_peer(net::relay_peer, cfg.server.c_str(), why)) {
        error = "net session: the relay server '" + cfg.server + "': " + why;
        return false;
    }
    N.link = N.udp.get();
    if (cfg.impair) {
        net::Impairment impairment;
        impairment.delay_us = cfg.impair_delay_us;
        impairment.jitter_us = cfg.impair_jitter_us;
        impairment.loss = cfg.impair_loss;
        N.impaired = std::make_unique<net::ImpairedLink>(*N.udp, N.clock, impairment, cfg.impair_seed);
        N.link = N.impaired.get();
    }
    const bool fixture_link = S.hooks && S.hooks->net_link;
    if (fixture_link) N.link = S.hooks->net_link(*N.link, N.clock);
    // Pairs of endpoints that have no path to each other talk through endpoint 0 (include/sk2_net_relay.hpp), or, in a session
    // that came out of a room, through the relay server (include/sk2_net_room.hpp). Above the impairment, so that what the
    // host passes on is impaired like everything else it sends: two hops, twice the bad network.
    N.routes = net::Routes{};
    if (!net::parse_routes(cfg.routes, N.endpoints, N.routes, !cfg.server.empty())) {
        error = "net session: the routes '" + cfg.routes + "' are not pairs of endpoints 1.." + std::to_string(N.endpoints - 1) + " (like 1-2,1-3)";
        return false;
    }
    if (!cfg.server.empty()) {
        for (unsigned k = 0; k < N.endpoints; ++k)
            if (cfg.server_slot[k] >= net::room_slots || cfg.server_token == 0) {
                error = "net session: the seat in the relay server's room is not complete";
                return false;
            }
        std::array<std::uint8_t, net::max_endpoints> slots{};
        for (unsigned k = 0; k < net::max_endpoints; ++k) slots[k] = cfg.server_slot[k];
        // The server passes a datagram on when it arrives: no forwarding thread here, and nothing to queue.
        N.room = std::make_unique<net::RoomSessionLink>(*N.link, N.endpoints, cfg.self, N.routes, slots, cfg.server_token, static_cast<std::uint8_t>(cfg.test_block));
        N.link = N.room.get();
    } else if (N.routes.any() || cfg.test_block != 0) {
        std::uint32_t session = cfg.relay_session;
        if (session == 0) { // no lobby gave one: the same on every endpoint that has the same routes
            session = 2166136261u;
            for (const unsigned char byte : "sk2-relay " + net::to_text(N.routes, N.endpoints) + " of " + std::to_string(N.endpoints)) { session ^= byte; session *= 16777619u; }
            session |= 1u;
        }
        N.relay = std::make_unique<net::RelayLink>(*N.link, N.endpoints, cfg.self, N.routes, session, static_cast<std::uint8_t>(cfg.test_block));
        N.link = N.relay.get();
        // The host passes a relayed datagram on when it arrives, not when its game looks at the socket next (once per tick):
        // a thread that sleeps on the socket does that. A layer that holds datagrams back by itself is looked at every millisecond.
        if (cfg.self == 0 && N.routes.any()) {
            N.relay_pump = std::make_unique<net::RelayPump>(*N.relay, *N.udp, cfg.impair || fixture_link ? 1 : 20);
            N.forwarding = true;
        }
    }
    net::Config config;
    config.endpoints = N.endpoints;
    config.self = cfg.self;
    for (unsigned port = 0; port < pad_count; ++port) config.port_owner[port] = static_cast<std::int8_t>(cfg.port_owner[port]);
    N.identity = net_identity(identity, start_tick);
    config.identity = N.identity;
    std::random_device device;
    config.nonce = static_cast<std::uint32_t>(device()) | 1u;
    config.hash_interval = cfg.hash_every;
    config.timeout_us = cfg.timeout_ms * 1000;
    config.connect_timeout_us = cfg.connect_timeout_ms * 1000;
    // A tape is played: the session is finite, and a peer that finishes first and says goodbye is no failure for the others.
    config.total_frames = S.source->total() == UINT64_MAX ? 0 : S.source->total() - S.prologue_frames;
    if (S.hooks && S.hooks->net_timer_scale > 0) {
        const double scale = S.hooks->net_timer_scale;
        for (std::uint64_t* timer : {&config.hello_interval_us, &config.start_delay_us, &config.start_resend_us, &config.resend_interval_us,
                                     &config.ack_delay_us, &config.report_interval_us, &config.silent_us})
            *timer = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(static_cast<double>(*timer) * scale));
    }
    N.endpoint = std::make_unique<net::Endpoint>(config, *N.link, N.clock);
    if (N.endpoint->state() == net::State::failed) {
        error = std::string("net session: ") + N.endpoint->error();
        return false;
    }
    return true;
}

// What has arrived for the remote ports goes to the scheduler (in frame order per port: the transport's promise), up to
// net::receive_window frames ahead of this side's tick. No honest game is that far ahead; a member that sends frames of a
// far future would otherwise grow the scheduler's memory without end. What is not taken stays in the transport's window,
// which then refuses more (its back-pressure), and is taken when the tick gets there.
void net_drain(std::uint64_t tick) {
    auto& N = S.net;
    N.tick_lag_known = false;
    const std::uint64_t limit = tick + net::receive_window;
    for (unsigned port = 0; port < pad_count; ++port) {
        const int owner = S.settings.net.port_owner[port];
        if (owner < 0 || owner == static_cast<int>(S.settings.net.self)) continue;
        std::uint64_t frame = 0;
        net::PadInput input;
        bool any = false;
        while (S.prologue_frames + N.remote_next[port] < limit && N.endpoint->next(port, frame, input)) {
            frame += S.prologue_frames;
            S.scheduler->add_confirmed(port, frame, PadInput{input.buttons, input.x, input.y});
            ++N.remote_next[port];
            any = true;
        }
        if (!any) continue;
        const auto lag = static_cast<std::int64_t>(tick) - static_cast<std::int64_t>(frame);
        const auto k = static_cast<std::size_t>(owner);
        N.lag_last[k] = lag;
        N.lag_max[k] = N.lag_known[k] ? std::max(N.lag_max[k], lag) : lag;
        N.lag_known[k] = true;
        N.tick_lag = N.tick_lag_known ? std::max(N.tick_lag, lag) : lag;
        N.tick_lag_known = true;
    }
}

// Receives, runs the transport's timers and sends what is due. False: the transport failed and the session halted with its
// message (a peer left or fell silent, a state hash differs, the identity differs, ...).
bool net_poll() {
    auto& N = S.net;
    if (!N.endpoint || N.closed) return true;
    {
        sk2::slow_calls::Scope scope("net_poll"); // the socket: everything pending is received, what is due is sent
        N.endpoint->poll();
    }
    if (N.endpoint->state() != net::State::failed) return true;
    // The class of the failure, for the frontend's plain words.
    const std::string text = N.endpoint->error();
    switch (N.endpoint->error_code()) {
    case net::Error::left: S.error_kind = text.find("refused the session") != std::string::npos ? "peer_refused"
                                        : text.find("stopped with an error") != std::string::npos ? "peer_error" : "left"; break;
    case net::Error::timeout: S.error_kind = "timeout"; break;
    case net::Error::desync: S.error_kind = "desync"; break;
    case net::Error::identity: S.error_kind = "identity"; break;
    case net::Error::version: S.error_kind = "version"; break;
    default: S.error_kind = "internal"; break;
    }
    S.error_endpoint = N.endpoint->error_endpoint();
    halt_session(net_error_text(), false);
    return false;
}

// Before tick 0: report ready, then wait for the start instant every endpoint agrees on. True once it is known; it is the
// pacing base (tick t is due at start + t * period).
bool net_connect() {
    auto& N = S.net;
    if (!N.ready_sent) {
        N.endpoint->set_ready(true);
        N.ready_sent = true;
        publish_status();
    }
    if (!N.endpoint->start_known()) {
        const auto now = now_ns();
        if (now - N.status_at_ns >= 250'000'000) { // who is linked and ready changes while nothing else does
            N.status_at_ns = now;
            publish_status();
        }
        return false;
    }
    // Tick P (the first tick after the prologue) is due at the agreed instant: the base lies P periods before it. Unsigned
    // arithmetic on purpose: the base may wrap below zero, and base + tick * period wraps back for every tick >= P.
    S.base_ns = N.endpoint->start_time_us() * 1000 - S.prologue_frames * static_cast<std::uint64_t>(S.settings.period_us) * 1000;
    S.base_set = true;
    set_state(State::starting);
    return true;
}

// While connecting: true when the start announcement can come at any moment (every peer is linked and ready), so the transport
// is polled closely: the announcement is timed when it is read.
bool net_start_imminent() {
    const auto& N = S.net;
    for (unsigned k = 0; k < N.endpoints; ++k) {
        if (k == S.settings.net.self) continue;
        const auto peer = N.endpoint->peer(k);
        if (!peer.linked || !peer.ready) return false;
    }
    return true;
}

// Time sync, once per tick before its deadline. Both machines produce frame f at the same tick, so how long after its own frame f
// a machine sees the peer's frame f is the one-way latency plus how far its tick clock is ahead of the peer's; the peer measures
// the latency minus the same offset. For peer k, (local advantage - remote advantage) / 2 is therefore how far this machine's tick
// clock is ahead of k's, in time (PeerStatus::local_advantage_us; the latency cancels), and at zero both see each other's inputs
// equally early. The machine that is ahead makes its ticks a little longer, in proportion to its lead; one that is behind does
// nothing. No tick is ever skipped and nothing that is committed changes: only deadlines move.
// The measure is in time because a count of frames cannot see less than a frame: with it, and a dead band of 0.75 frame, one
// machine of a real session stayed 0.3 frame (10 ms) ahead for the whole session, saw every input of its peer just after the
// tick that needed it and rolled back in 23% of its ticks, the other in 2%. The dead band is now 0.1 frame; the estimate is the
// smallest of the last 8 frames on both sides, so a delayed datagram does not move it, and the loop (a stretch of lead / 32 per
// tick on an average over 4 ticks) settles without overshoot: the machine that was behind never stretches.
void net_sync(std::uint64_t period) {
    auto& N = S.net;
    if (!N.sync_pending) return;
    N.sync_pending = false;
    N.tick_stretch_ns = 0;
    if (N.closed) return;
    bool any = false;
    double lead = 0;
    for (unsigned k = 0; k < N.endpoints; ++k) {
        if (k == S.settings.net.self) continue;
        const auto peer = N.endpoint->peer(k);
        if (!peer.advantage_known) continue; // no sample or no report yet
        const double ahead = (static_cast<double>(peer.local_advantage_us) - static_cast<double>(peer.remote_advantage_us)) * 1000.0 / 2.0 /
                             static_cast<double>(period);
        lead = any ? std::max(lead, ahead) : ahead;
        any = true;
    }
    if (!any) return;
    N.lead += (lead - N.lead) / sync_smoothing;
    if (N.lead <= sync_threshold || (S.hooks && S.hooks->mutation == 8)) return;
    const auto stretch = static_cast<std::uint64_t>(std::min(N.lead, sync_lead_cap) * sync_gain * static_cast<double>(period));
    S.base_ns += stretch;
    N.tick_stretch_ns = stretch;
    N.stretch_total_ns += stretch;
    ++N.stretched_ticks;
}

// The state hash of a frontier that is a multiple of the interval, at every visit: the first time forward and every time a
// re-simulation passes it. What is hashed: guest RAM over the checkpoint extents without the threads' host context pointers, and
// the digest of every checkpoint domain except `overlays` (it depends on the build) and `sk2_audit` (it depends on which
// diagnostics a machine has switched on). These are fields a session and the straight replay of its committed tape agree in at
// every frontier, so two machines whose committed inputs are equal agree in them too.
void net_visit(std::uint8_t* rdram, std::uint64_t frontier) {
    auto& N = S.net;
    const unsigned every = S.settings.net.hash_every;
    const std::uint64_t first = S.prologue_frames; // the transport's frame 0
    if (frontier < first || (frontier - first) % every != 0 || frontier < N.hash_next) return;
    static const char* const excluded[] = {"overlays", "sk2_audit"};
    const auto started = now_ns();
    std::uint64_t digest = 0;
    std::string why;
    if (ultramodern::checkpoint::state_digest(rdram, excluded, 2, digest, why)) {
        N.visits[frontier] = digest;
        ++N.hashes_taken;
    } else { // this visit cannot be hashed: an older value of the frontier must not be sent in its place
        N.visits.erase(frontier);
        S.last_refusal = "state hash of frame " + std::to_string(frontier) + ": " + why;
    }
    N.cost_hash.add(now_ns() - started);
    if (S.hooks && S.hooks->mutation == 9 && N.visits.count(frontier) && !N.closed &&
        N.endpoint->state() == net::State::running && N.endpoint->wants_hash(frontier - first)) { // tests: sent before it is final
        N.endpoint->submit_hash(frontier - first, digest);
        N.visits.erase(frontier);
        N.hash_next = frontier + every;
        ++N.hashes_submitted;
    }
}

// The end of a tick. The value of a hash frontier is final when every input below it is confirmed, the tick in which the last of
// them arrived has run its rollback, and the frontier is simulated: then, and only then, it is submitted. Ascending, each once.
void net_submit() {
    auto& N = S.net;
    if (N.closed || N.endpoint->state() != net::State::running) return;
    const unsigned every = S.settings.net.hash_every;
    const std::uint64_t limit = std::min<std::uint64_t>(S.scheduler->committed(), step::counters_get().completed);
    for (; N.hash_next <= limit; N.hash_next += every) {
        const auto found = N.visits.find(N.hash_next);
        if (found == N.visits.end()) { // refused at its last visit
            ++N.hashes_skipped;
            continue;
        }
        if (N.endpoint->wants_hash(N.hash_next - S.prologue_frames) && N.endpoint->submit_hash(N.hash_next - S.prologue_frames, found->second)) {
            ++N.hashes_submitted;
            N.hash_submitted = true;
            N.hash_submitted_frame = N.hash_next;
        }
        N.visits.erase(found);
    }
}

// A tape-source session is complete (every frame confirmed and simulated). It stays until nobody needs this endpoint any more:
// every peer that is still there has acknowledged the local inputs and holds the last local hash, and the last hash of every
// peer was compared; or until the linger time is over. Then it says goodbye (the transport knows the session is finite: for a
// peer that holds all of this endpoint's frames the goodbye is no failure). True: finished.
bool net_finished() {
    auto& N = S.net;
    if (N.closed || N.endpoint->state() != net::State::running) return true;
    const auto now = now_ns();
    if (N.finish_since_ns == 0) N.finish_since_ns = now;
    bool settled = N.endpoint->flushed();
    for (unsigned k = 0; settled && N.hash_submitted && k < N.endpoints; ++k) {
        if (k == S.settings.net.self) continue;
        const auto peer = N.endpoint->peer(k);
        settled = peer.hash_verified && peer.hash_verified_frame + S.prologue_frames >= N.hash_submitted_frame;
    }
    const std::uint64_t linger = S.settings.net.linger_ms * 1'000'000ull;
    if (!settled && now - N.finish_since_ns < linger) return false;
    // The host of a session with routes is also the way between the members that have no path to each other: it stays until
    // each of them has said goodbye (they finish among themselves through it), or until twice the linger time is over.
    if (S.settings.net.self == 0 && N.routes.any() && !N.room && now - N.finish_since_ns < 2 * linger)
        for (unsigned k = 1; k < N.endpoints; ++k)
            if (N.routes.via[k] != 0 && !N.endpoint->peer(k).gone) return false;
    net_close();
    return true;
}

// ---- the per-tick log (SK2_ROLLBACK_LOG) ----------------------------------------------------------------------------------
// One JSON line per tick: t, head (frames simulated at the end of the tick), late_ns (tick start minus its deadline, 0 unpaced or early),
// sample_ns (the sample step: a copy of the newest device snapshot, and on the net feed the queueing of the local frames), work_ns
// (the whole tick), depth (frames re-simulated by this tick's rollback, 0 = none), resim (hidden frames of the tick: the rollback's
// plus catch-up steps), stall (the tick could not advance), miss (it ended after its deadline).
// Where a stall went: tail_ns (the previous tick's time after its work was measured: net submit, its log line, the status
// snapshot; a long tail makes this tick late), aqcall_ns (the longest host audio-queue call since the previous line, SDL's lock
// included; it runs inside a frame, so it is part of work) and twr_ns (time spent writing the SK2_CHECKPOINT_TIMING file since
// the previous line, 0 without that file; also part of work). gfx_ns and present_ns are the renderer's side of a visible frame:
// the longest display list drawn since the previous line (the guest waits for it: part of work) and the longest picture
// presented (the next display list waits behind it). A long frame with neither, and a short aqcall_ns, is the guest's own.
// wall_ms is the wall clock when the line was written (milliseconds since 1970 UTC; the header has one too). A live source adds
// snap (the device snapshot the tick used: 0 fresh, 1 repeated - the producer published nothing since the tick before and the
// inputs held their value, 2 stale - older than 250 ms, every slot neutral, 3 none published yet) and snap_age_us (its age).
// The net feed adds: hold (the tick is repeated: the simulation could not follow), lead (frames ahead of the peers, smoothed),
// stretch_us (how much time sync lengthened this tick), rlag (tick minus the newest remote frame delivered in it; null: none came),
// rtt_us (the largest smoothed round trip), nrep (repair blocks sent so far) and hver (the newest frontier whose hash every peer
// confirmed; -1: none yet).
#if defined(__clang__) || defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
void log_printf(const char* format, ...) { // appends to the line being composed
    char text[1024];
    va_list arguments;
    va_start(arguments, format);
    const int size = std::vsnprintf(text, sizeof text, format, arguments);
    va_end(arguments);
    if (size > 0) S.log_line.append(text, std::min<std::size_t>(static_cast<std::size_t>(size), sizeof text - 1));
}
std::string log_take_line() { // closes the JSON object and the line
    S.log_line += "}\n";
    std::string line = std::move(S.log_line);
    S.log_line.clear();
    return line;
}
void log_header() {
    if (!S.log_writer) return;
    log_printf("{\"type\":\"header\",\"format\":\"sk2-session-log\",\"version\":1,\"source\":\"%s\",\"period_us\":%lld,\"window\":%u,"
                 "\"delay\":[%u,%u,%u,%u],\"players\":%u,\"predict_from\":%llu,\"wall_ms\":%llu", S.settings.live ? "live" : "tape",
                 static_cast<long long>(S.settings.period_us), S.settings.window, S.settings.delay[0], S.settings.delay[1],
                 S.settings.delay[2], S.settings.delay[3], S.settings.players, static_cast<unsigned long long>(S.settings.predict_from),
                 static_cast<unsigned long long>(wall_ms()));
    if (S.net.enabled) {
        const auto& cfg = S.settings.net;
        log_printf(",\"feed\":\"net\",\"self\":%u,\"endpoints\":%u,\"port_owner\":[%d,%d,%d,%d],\"input_delay\":%u,\"hash_every\":%u",
                     cfg.self, S.net.endpoints, cfg.port_owner[0], cfg.port_owner[1], cfg.port_owner[2], cfg.port_owner[3], cfg.input_delay,
                     cfg.hash_every);
    }
    // The header is written here, before the session's first tick and before the writer has had a line: it is in the file at
    // once (a log can be followed while the session runs), and nothing else writes the file yet.
    const std::string header = log_take_line();
    std::fwrite(header.data(), 1, header.size(), S.log);
    std::fflush(S.log);
}
void log_tick(std::uint64_t work_ns, bool miss) {
    if (!S.log_writer) return;
    const auto& counters = S.scheduler->counters();
    const auto audio = sk2::audio_reserve::snapshot();
    log_printf("{\"t\":%llu,\"head\":%llu,\"late_ns\":%llu,\"sample_ns\":%llu,\"work_ns\":%llu,\"depth\":%llu,\"resim\":%llu,"
                 "\"stall\":%d,\"miss\":%d,\"aq\":%u,\"abuf\":%llu,\"aund\":%llu,\"adrop\":%llu", static_cast<unsigned long long>(S.tick),
                 static_cast<unsigned long long>(step::counters_get().completed), static_cast<unsigned long long>(S.tick_late_ns),
                 static_cast<unsigned long long>(S.tick_sample_ns), static_cast<unsigned long long>(work_ns),
                 static_cast<unsigned long long>(counters.resim_frames - S.tick_resim0),
                 static_cast<unsigned long long>(S.hidden_frames - S.tick_hidden0),
                 counters.stalled_ticks > S.tick_stalled0 ? 1 : 0, miss ? 1 : 0, audio.queued_last_ms,
                 static_cast<unsigned long long>(audio.buffers), static_cast<unsigned long long>(audio.underruns),
                 static_cast<unsigned long long>(audio.drops));
    const auto timing_write = step::timing::write_ns();
    log_printf(",\"tail_ns\":%llu,\"aqcall_ns\":%llu,\"twr_ns\":%llu,\"wall_ms\":%llu", static_cast<unsigned long long>(S.tail_ns),
                 static_cast<unsigned long long>(sk2::audio_reserve::take_call_max_ns()),
                 static_cast<unsigned long long>(timing_write - S.timing_write0), static_cast<unsigned long long>(wall_ms()));
    if (S.live) {
        const auto devices = S.live->stats();
        log_printf(",\"snap\":%u,\"snap_age_us\":%llu", static_cast<unsigned>(devices.found),
                     static_cast<unsigned long long>(devices.age_ns / 1000));
    }
    // Where a long frame went on the renderer's side: the longest display list drawn and the longest picture presented since
    // the previous line (the guest waits for the first; the next display list waits behind the second).
    const std::uint64_t gfx_ns = step::renderer_time::take_display_list_max_ns(), present_ns = step::renderer_time::take_present_max_ns();
    log_printf(",\"gfx_ns\":%llu,\"present_ns\":%llu", static_cast<unsigned long long>(gfx_ns), static_cast<unsigned long long>(present_ns));
    // The slow calls since the previous line (include/sk2_slow_calls.hpp): every call into the host that took 20 ms or more,
    // by name, with its thread and its wall clock. The renderer's two (timed on its own thread) are entered here.
    sk2::slow_calls::note("display_list", gfx_ns, "gfx");
    sk2::slow_calls::note("present", present_ns, "gfx");
    sk2::slow_calls::Entry slow[8];
    if (const std::size_t count = sk2::slow_calls::take(slow, 8)) {
        log_printf(",\"slow\":[");
        for (std::size_t index = 0; index < count; ++index)
            log_printf("%s{\"n\":\"%s\",\"ms\":%llu,\"th\":\"%s\",\"wall_ms\":%llu}", index ? "," : "", slow[index].name,
                       static_cast<unsigned long long>(slow[index].ns / 1'000'000), slow[index].thread, static_cast<unsigned long long>(slow[index].wall_ms));
        log_printf("]");
    }
    S.timing_write0 = timing_write;
    if (S.net.enabled) {
        const auto& N = S.net;
        std::uint32_t rtt = 0;
        std::uint64_t repairs = 0;
        long long verified = -1;
        bool first = true;
        for (unsigned k = 0; k < N.endpoints; ++k) {
            if (k == S.settings.net.self) continue;
            const auto peer = N.endpoint->peer(k);
            rtt = std::max(rtt, peer.rtt_us);
            repairs += peer.repair_blocks_sent;
            const long long theirs = peer.hash_verified ? static_cast<long long>(peer.hash_verified_frame) : -1;
            verified = first ? theirs : std::min(verified, theirs);
            first = false;
        }
        char lag[24] = "null";
        if (N.tick_lag_known) std::snprintf(lag, sizeof lag, "%lld", static_cast<long long>(N.tick_lag));
        log_printf(",\"hold\":%d,\"lead\":%.3f,\"stretch_us\":%llu,\"rlag\":%s,\"rtt_us\":%u,\"nrep\":%llu,\"hver\":%lld",
                     N.tick_held ? 1 : 0, N.lead, static_cast<unsigned long long>(N.tick_stretch_ns / 1000), lag, rtt,
                     static_cast<unsigned long long>(repairs), verified);
    }
    ++S.log_ticks;
    {
        sk2::slow_calls::Scope scope("log_line");
        S.log_writer->line(log_take_line()); // never waits for the file; a line that does not fit the queue is counted (log_dropped)
    }
}
// The last line: the session's totals, which also cover the tick that was in flight when the run ended (it never reached its own line).
void close_log() {
    if (!S.log_writer) return;
    std::string last;
    if (S.scheduler) {
        const auto& counters = S.scheduler->counters();
        log_printf("{\"type\":\"end\",\"ticks\":%llu,\"rollbacks\":%llu,\"resim_frames\":%llu,\"hidden_frames\":%llu,"
                     "\"stalled_ticks\":%llu,\"deadline_misses\":%llu", static_cast<unsigned long long>(S.tick),
                     static_cast<unsigned long long>(counters.rollbacks), static_cast<unsigned long long>(counters.resim_frames),
                     static_cast<unsigned long long>(S.hidden_frames), static_cast<unsigned long long>(counters.stalled_ticks),
                     static_cast<unsigned long long>(S.deadline_misses));
        if (S.net.enabled)
            log_printf(",\"held_ticks\":%llu,\"stretched_ticks\":%llu,\"stretch_total_us\":%llu,\"hashes_submitted\":%llu,"
                         "\"hashes_skipped\":%llu", static_cast<unsigned long long>(S.net.held_ticks),
                         static_cast<unsigned long long>(S.net.stretched_ticks), static_cast<unsigned long long>(S.net.stretch_total_ns / 1000),
                         static_cast<unsigned long long>(S.net.hashes_submitted), static_cast<unsigned long long>(S.net.hashes_skipped));
        log_printf(",\"log_dropped\":%llu", static_cast<unsigned long long>(S.log_writer->dropped())); // lines the writer's queue had no room for
        log_printf(",\"slow_calls\":%llu", static_cast<unsigned long long>(sk2::slow_calls::recorded()));
        last = log_take_line();
    }
    S.log_writer->close(std::move(last)); // everything queued is written before this returns
    S.log_writer.reset();
    std::fclose(S.log);
    S.log = nullptr;
}

void note_work(std::uint64_t ns) {
    if (S.work_ns.size() < work_samples) S.work_ns.push_back(ns);
    else S.work_ns[S.work_next++ % work_samples] = ns;
    S.work_last_ns = ns;
}

void end_tick() {
    S.spectator.settle(S.host.rdram, S.scheduler->committed());
    const auto now = now_ns();
    note_work(now - S.tick_start_ns);
    const bool in_prologue = S.state == State::prologue; // unpaced and local: no deadline, no hash, no hold
    const auto period = in_prologue ? 0 : static_cast<std::uint64_t>(S.settings.period_us) * 1000;
    bool missed = false;
    if (period > 0) {
        const auto next_deadline = S.base_ns + (S.tick + 1) * period;
        if (now > next_deadline) { // F7: never skip a tick (that would desynchronise the frame count); rebase after a long stall
            ++S.deadline_misses;
            missed = true;
            if (now - next_deadline > 8 * period) {
                S.base_ns = now - (S.tick + 1) * period;
                ++S.deadline_resets;
            }
        }
    }
    bool repeat = false;
    if (S.net.enabled && !in_prologue) {
        {
            sk2::slow_calls::Scope scope("net_submit");
            net_submit();
        }
        // The tick clock does not run away from the simulation. When a peer's inputs are missing for so long that the window
        // rule stops the frames, the tick is repeated a period later instead of counted: nothing new is sampled meanwhile, and
        // when the inputs come the game goes on from where it stood instead of racing through everything it missed. The peers
        // see this machine fall behind and stretch their ticks (time sync) until the clocks agree again.
        const std::uint64_t target = std::min<std::uint64_t>(S.tick + 1, S.source->total());
        repeat = target > step::counters_get().completed + S.settings.max_catchup;
        if (repeat) {
            S.base_ns += period;
            ++S.net.held_ticks;
        }
        S.net.tick_held = repeat;
        S.net.sync_pending = true;
    }
    log_tick(now - S.tick_start_ns, missed);
    if (!repeat) ++S.tick;
    S.in_tick = false;
    if ((++S.ticks_run & 7) == 0) { // a snapshot: every state change, the end of the run and every 8th tick publish it
        sk2::slow_calls::Scope scope("status_snapshot");
        publish_status();
    }
    S.tail_ns = now_ns() - now;
}

// The pad a confirmation is delivered as. (Test mutation 4 swaps pads 1 and 2.)
unsigned routed(unsigned pad) {
    if (S.hooks && S.hooks->mutation == 4) return pad == 1 ? 2 : pad == 2 ? 1 : pad;
    return pad;
}

// A tick of the prologue: frame `tick` is known in full (the script, or the source's own record), so every pad is confirmed
// at once, the remote ones too. Nothing is sampled from a device, nothing is sent, nothing can be mispredicted.
void deliver_prologue(std::uint64_t tick) {
    Frame truth;
    if (!S.script.empty()) truth = S.script[static_cast<std::size_t>(tick)];
    else if (!S.source->sample(tick, truth)) return; // begin_installed() checked that the source is long enough
    S.tick_sample_ns = 0;
    if (!S.net.enabled) S.sampled.push_back(truth);
    S.scheduler->add_frame_fields(tick, fields_of(truth));
    for (unsigned pad = 0; pad < pad_count; ++pad) {
        const auto input = pad_of(truth, pad);
        if (S.settings.delay[pad] == 0) S.scheduler->add_local_input(routed(pad), tick, input);
        else S.scheduler->add_confirmed(routed(pad), tick, input);
    }
}

// Observe only real device samples, before the delay queue. A stale or detached controller's synthetic neutral
// frame isn't a Z release. Neither resimulation nor a repeated network tick asks the source for an old frame.
bool sample_input(std::uint64_t frame, Frame& truth) {
    if (!S.source->sample(frame, truth)) return false;
    const int port = S.spectator.local();
    if (port >= 0 && !S.live->detached(port) && !S.live->no_device_layer()) {
        const auto stats = S.live->stats();
        if (stats.found == LiveSource::Found::fresh && !stats.captured)
            S.spectator.sample(S.host.rdram, S.last_frontier, (truth.pads[port].buttons & prologue::button_z) != 0);
    }
    return true;
}

// The tick's inputs, loopback netplay: the local pads (delay 0) know frame t at tick t; a remote pad's frame f arrives at
// tick f + D[pad]. The scheduler cannot tell this from a network.
void deliver_inputs(std::uint64_t tick) {
    Frame truth;
    const auto sample_start = now_ns();
    const bool sampled = sample_input(tick, truth);
    note_sample(now_ns() - sample_start);
    if (sampled) {
        S.sampled.push_back(truth);
        S.scheduler->add_frame_fields(tick, fields_of(truth));
    }
    for (unsigned pad = 0; pad < pad_count; ++pad) {
        const auto delay = S.settings.delay[pad];
        if (tick < delay || tick - delay >= S.sampled.size()) continue;
        const auto frame = tick - delay;
        if (frame < S.prologue_frames) continue; // confirmed in the prologue already
        const auto input = pad_of(S.sampled[static_cast<std::size_t>(frame)], pad);
        if (delay == 0) S.scheduler->add_local_input(routed(pad), frame, input);
        else S.scheduler->add_confirmed(routed(pad), frame, input);
    }
}

// The tick's inputs, net feed. Local: every frame up to tick + d that is not produced yet (one per tick, plus the first d at
// tick 0) gets its frame-level fields, the input of each local port (sent to the peers and confirmed here) and the input of the
// ports nobody owns. A live source samples the devices once, for frame tick + d; the d frames before the first sample are
// neutral. A tape source reads record `frame`, so the committed tape equals the tape whatever d is. Remote: whatever the
// transport holds. Repeating a tick produces nothing new locally. False: the session halted.
bool deliver_net(std::uint64_t tick) {
    auto& N = S.net;
    const auto& cfg = S.settings.net;
    const bool transport_up = !N.closed;
    const std::uint64_t total = S.source->total();
    const auto sample_start = now_ns();
    while (N.local_next <= tick + cfg.input_delay && N.local_next < total) {
        const std::uint64_t frame = N.local_next;
        Frame truth;
        if (S.live && frame < S.prologue_frames + cfg.input_delay) {
            FrameFields fields;
            fields.fresh = frame != 0;
            truth = frame_of(fields, {});
        } else if (!sample_input(frame, truth)) {
            break;
        }
        S.scheduler->add_frame_fields(frame, fields_of(truth));
        for (unsigned port = 0; port < pad_count; ++port) {
            const int owner = cfg.port_owner[port];
            if (owner >= 0 && owner != static_cast<int>(cfg.self)) continue; // a remote port: its owner sends it
            const PadInput input = pad_of(truth, port);
            if (owner >= 0 && transport_up)
                N.endpoint->send_local(port, frame - S.prologue_frames, net::PadInput{input.buttons, input.x, input.y});
            S.scheduler->add_local_input(port, frame, input);
        }
        ++N.local_next;
    }
    note_sample(now_ns() - sample_start);
    if (transport_up && !net_poll()) return false; // sends the new frames; a refused send_local shows here as a failure
    net_drain(tick);
    return true;
}

// One scheduler event on the idle guest. False: the session halted. `advanced` is set when a frame was granted.
bool execute(std::uint8_t* rdram, const Event& event, bool& advanced) {
    if (S.hooks && S.hooks->before_event) S.hooks->before_event(event);
    std::string why;
    const auto started = now_ns();
    switch (event.kind) {
    case Event::Kind::save: {
        const bool ok = ring::save(rdram, event.frame, why);
        if (ok) ++S.checkpoints;
        else { ++S.checkpoint_refusals; S.last_refusal = why; }
        S.scheduler->event_result(event, ok, why);
        break;
    }
    case Event::Kind::load: {
        const bool ok = ring::restore(rdram, event.frame, why);
        if (ok) {
            ++S.restores;
            S.expect_completed = event.frame;
            S.expect_valid = true;
            S.last_frontier = event.frame; // the restored frontier is a visit of its own: the fixtures snapshot it
            if (S.hooks && S.hooks->on_frontier) S.hooks->on_frontier(event.frame);
        }
        else { ++S.restore_refusals; S.last_refusal = why; }
        S.scheduler->event_result(event, ok, why);
        if (!ok) {
            halt_session(S.scheduler->halt_reason(), true);
            return false;
        }
        break;
    }
    case Event::Kind::advance: {
        S.history.set_served(event.frame, event.inputs, event.predicted_mask);
        // Shown: the one visible frame of the tick. Heard: every frame simulated for the first time, the hidden catch-up
        // frames included; only a re-simulation after a load is muted (its audio was heard at the first simulation). A frame
        // of the prologue is neither shown nor heard: it is run as fast as the machine can.
        const bool in_prologue = event.frame < S.prologue_frames;
        if (!step::session::step(!event.visible || in_prologue, event.rolling_back || in_prologue)) {
            halt_session("session could not grant frame " + std::to_string(event.frame), false);
            return false;
        }
        if (event.visible && !in_prologue) ++S.visible_frames; else ++S.hidden_frames;
        S.expect_completed = event.frame + 1;
        S.expect_valid = true;
        advanced = true;
        break;
    }
    }
    if (S.hooks && S.hooks->event_cost_ns && S.hooks->advance_ns) S.hooks->advance_ns(S.hooks->event_cost_ns(event));
    if (event.kind == Event::Kind::save) S.cost_save.add(now_ns() - started);
    else if (event.kind == Event::Kind::load) S.cost_restore.add(now_ns() - started);
    return true;
}

step::session::Result hook(RDRAM_ARG1) {
    using Action = step::session::Action;
    S.host.rdram = rdram;
    if (!S.begun || S.state == State::stopped || S.state == State::off) return {};
    if (S.advance_start_ns) { // the frame granted by the previous call has completed and the guest is idle again
        (S.advance_visible ? S.cost_visible : S.cost_hidden).add(now_ns() - S.advance_start_ns);
        S.advance_start_ns = 0;
    }
    const auto counters = step::counters_get();
    if (S.state == State::boot) boot(rdram);
    if (counters.completed != S.last_frontier) {
        S.last_frontier = counters.completed;
        S.spectator.revisit(rdram, counters.completed);
        if (S.hooks && S.hooks->on_frontier) S.hooks->on_frontier(counters.completed);
        if (S.net.enabled) net_visit(rdram, counters.completed);
    }
    if (S.state == State::halted || S.state == State::done) {
        // The transport has stopped, but it is still polled: a machine that is started late gets its answer (this session is
        // over, and why) and stops instead of waiting for ever.
        if (S.net.endpoint) S.net.endpoint->poll();
        return {};
    }
    if (S.net.enabled && !net_poll()) return {};
    if (S.state == State::assigning) { // the frontend binds devices to players: no tick, no sample, until it says ready
        std::string why;
        const bool ready = S.live->ready(why);
        if (!ready) {
            if (why != S.assign_wait) { S.assign_wait = why; publish_status(); }
            return {};
        }
        S.assign_wait.clear();
        S.base_set = false;
        set_state(first_state());
    }
    if (S.state == State::connecting && !net_connect()) {
        // Not everybody is there yet: the frontier is published, so the frontend keeps drawing, and the idle loop asks again
        // every 10 ms. Once the announcement can come the transport is polled closely instead.
        if (!net_start_imminent()) return {};
        return {Action::wait, net_wait() / 2};
    }
    if (S.expect_valid && counters.completed != S.expect_completed) {
        halt_session("session lost sync: the frontier is " + std::to_string(counters.completed) + ", expected " +
                     std::to_string(S.expect_completed), false);
        return {};
    }
    for (;;) {
        if (!S.in_tick) {
            if (S.scheduler->halted()) { halt_session(S.scheduler->halt_reason(), true); return {}; }
            if (S.state == State::prologue && S.tick >= S.prologue_frames) {
                // Every frame of the prologue is simulated (one per tick; nothing was predicted). The state every machine
                // must have reached is hashed for the status, and the session proper begins: connect, or run.
                if (counters.completed != S.prologue_frames) {
                    halt_session("the prologue ended at frontier " + std::to_string(counters.completed) + ", expected " + std::to_string(S.prologue_frames), false);
                    return {};
                }
                static const char* const excluded[] = {"overlays", "sk2_audit"};
                std::string why;
                S.prologue_hashed = ultramodern::checkpoint::state_digest(rdram, excluded, 2, S.prologue_hash, why);
                S.prologue_done = true;
                S.base_set = false;
                set_state(after_prologue());
                if (S.net.enabled) return {Action::wait, net_wait()}; // the next call reports ready and waits for the start
            }
            if (S.scheduler->done()) {
                if (S.net.enabled && !net_finished()) return {Action::wait, net_wait()};
                set_state(State::done);
                step::finish_after_drain();
                return {};
            }
            if (S.net.enabled) { // a net session cannot pause: the peers would stall and then give this machine up
                S.resume_requested.store(false);
                if (S.pause_requested.exchange(false)) {
                    S.last_refusal = "pause is not available in a net session";
                    publish_status();
                }
            } else if (S.state == State::running) {
                S.resume_requested.store(false); // a resume while running is a no-op and must not pre-empt a later pause
                if (S.pause_requested.exchange(false)) set_state(State::paused);
            }
            if (S.state == State::paused) {
                if (!S.resume_requested.exchange(false)) return {};
                S.base_set = false; // re-anchor the schedule: no catch-up burst after a pause
                set_state(State::running);
            }
            const auto period = S.state == State::prologue ? 0 : static_cast<std::uint64_t>(S.settings.period_us) * 1000;
            if (period > 0) {
                if (S.net.enabled) net_sync(period);
                if (!S.base_set) { S.base_ns = now_ns() - S.tick * period; S.base_set = true; }
                const auto deadline = S.base_ns + S.tick * period;
                const auto now = now_ns();
                if (now < deadline) {
                    if (S.hooks && S.hooks->advance_ns) S.hooks->advance_ns(deadline - now);
                    else {
                        const auto wait = static_cast<std::int64_t>(deadline - now);
                        return {Action::wait, S.net.enabled ? std::min(wait, net_wait()) : wait};
                    }
                }
            }
            if (S.state == State::starting) set_state(State::running);
            sk2::slow_calls::name_thread("tick");
            S.tick_start_ns = now_ns();
            S.tick_late_ns = period > 0 && S.tick_start_ns > S.base_ns + S.tick * period ? S.tick_start_ns - (S.base_ns + S.tick * period) : 0;
            S.tick_resim0 = S.scheduler->counters().resim_frames;
            S.tick_hidden0 = S.hidden_frames;
            S.tick_stalled0 = S.scheduler->counters().stalled_ticks;
            if (S.hooks && S.hooks->on_tick) S.hooks->on_tick(S.tick, S.tick_start_ns);
            if (S.state == State::prologue) deliver_prologue(S.tick);
            else if (!S.net.enabled) deliver_inputs(S.tick);
            else if (!deliver_net(S.tick)) return {};
            S.scheduler->begin_tick(S.tick);
            S.in_tick = true;
        }
        Event event;
        if (!S.scheduler->next_event(event)) {
            if (S.scheduler->halted()) { halt_session(S.scheduler->halt_reason(), true); return {}; }
            end_tick();
            continue;
        }
        bool advanced = false;
        if (!execute(rdram, event, advanced)) return {};
        if (advanced) {
            S.advance_visible = event.visible && event.frame >= S.prologue_frames;
            S.advance_start_ns = now_ns();
            return {Action::proceed, 0};
        }
    }
}

bool parse_unsigned(const char* text, std::uint64_t low, std::uint64_t high, std::uint64_t& out) {
    if (!text || !*text) return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (errno != 0 || *end != '\0' || text[0] == '-' || value < low || value > high) return false;
    out = value;
    return true;
}

// Where the SK2_ROLLBACK_* values are read: the process environment, or the function settings_from() was given.
const std::function<const char*(const char*)>* env_source = nullptr;
const char* raw_env(const char* name) { return env_source ? (*env_source)(name) : std::getenv(name); }
const char* env(const char* name) {
    const char* value = raw_env(name);
    return value && *value ? value : nullptr;
}

[[noreturn]] void refuse(const std::string& why) { throw std::runtime_error("rollback session refused: " + why); }

std::vector<std::string> split(const std::string& text, char separator) {
    std::vector<std::string> parts;
    std::size_t at = 0;
    for (;;) {
        const auto next = text.find(separator, at);
        parts.push_back(text.substr(at, next == std::string::npos ? std::string::npos : next - at));
        if (next == std::string::npos) return parts;
        at = next + 1;
    }
}

// "a.b.c.d:port" with decimal octets and a port of 1..65535. Nothing is resolved: the transport takes numeric addresses only.
bool valid_address(const std::string& text) {
    const auto colon = text.find(':');
    if (colon == std::string::npos) return false;
    const auto octets = split(text.substr(0, colon), '.');
    std::uint64_t value = 0;
    if (octets.size() != 4) return false;
    for (const auto& octet : octets)
        if (octet.size() > 3 || !parse_unsigned(octet.c_str(), 0, 255, value)) return false;
    const std::string port = text.substr(colon + 1);
    return port.size() <= 5 && parse_unsigned(port.c_str(), 1, 65535, value);
}

// A non-negative decimal number with an optional fraction, at most `high`.
bool parse_number(const std::string& text, double high, double& out) {
    if (text.empty() || text.size() > 12 || text.find_first_not_of("0123456789.") != std::string::npos || text[0] == '.') return false;
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (*end != '\0' || !(value >= 0) || value > high) return false;
    out = value;
    return true;
}

// The net feed's settings: complete and consistent, or a refusal. Returns the number of ports that have an owner.
unsigned check_net(const Settings& settings) {
    const auto& n = settings.net;
    const auto endpoints = static_cast<unsigned>(n.peers.size());
    if (n.bind.empty()) refuse("SK2_ROLLBACK_FEED=net requires SK2_ROLLBACK_NET_BIND (a.b.c.d:port)");
    if (endpoints < 2 || endpoints > net::max_endpoints) refuse("SK2_ROLLBACK_NET_PEERS must list 2..4 endpoints (a.b.c.d:port,...)");
    if (n.self >= endpoints) refuse("SK2_ROLLBACK_NET_SELF must be 0.." + std::to_string(endpoints - 1) + " (" + std::to_string(endpoints) + " endpoints)");
    std::array<unsigned, net::max_endpoints> owned{};
    unsigned humans = 0;
    bool gap = false;
    for (unsigned port = 0; port < pad_count; ++port) {
        const int owner = n.port_owner[port];
        if (owner < -1 || owner >= static_cast<int>(endpoints))
            refuse("SK2_ROLLBACK_NET_PORTS: port " + std::to_string(port) + " names endpoint " + std::to_string(owner) + ", there are " +
                   std::to_string(endpoints));
        if (owner < 0) { gap = true; continue; }
        if (gap) refuse("SK2_ROLLBACK_NET_PORTS: the owned ports must be the first ones (port " + std::to_string(port) + " follows a port nobody owns)");
        ++owned[static_cast<std::size_t>(owner)];
        ++humans;
    }
    for (unsigned k = 0; k < endpoints; ++k)
        if (owned[k] == 0) refuse("SK2_ROLLBACK_NET_PORTS: endpoint " + std::to_string(k) + " owns no port");
    if (settings.players != 0 && settings.players != humans)
        refuse("SK2_ROLLBACK_PLAYERS is " + std::to_string(settings.players) + " but SK2_ROLLBACK_NET_PORTS gives " + std::to_string(humans) +
               " ports an owner");
    if (settings.period_us == 0) refuse("SK2_ROLLBACK_FEED=net needs a paced session (SK2_ROLLBACK_PERIOD_US > 0)");
    if (settings.start_paused) refuse("SK2_ROLLBACK_START_PAUSED is not available with SK2_ROLLBACK_FEED=net");
    if (settings.window < 1) refuse("SK2_ROLLBACK_FEED=net needs a window of at least 1 (SK2_ROLLBACK_WINDOW)");
    if (n.input_delay > max_delay) refuse("SK2_ROLLBACK_INPUT_DELAY must be 0.." + std::to_string(max_delay));
    if (n.hash_every < 1 || n.hash_every > 255) refuse("SK2_ROLLBACK_COMMIT_HASH_EVERY must be 1..255");
    if (n.timeout_ms < 100 || n.timeout_ms > 60000) refuse("the net timeout must be 100..60000 ms");
    return humans;
}
} // namespace

// ---- the live source -------------------------------------------------------------------------------------------------------
// A page of the board is a sequence lock: the producer makes its version odd, stores the fields and makes it even again; a reader
// that saw the same even version before and after its copy holds a whole snapshot. Every field is an atomic, so a copy that races
// a publication reads values that are thrown away, never undefined behaviour, and no reader ever waits. The producer writes the
// page that is NOT the newest and names it the newest when it is whole; a copy counts only if its page was the newest before and
// after, so what a reader gets is always a snapshot that was the published one at some moment of the read (a later read never
// returns an older snapshot), and it is lost only when a publication ends while it is made.
void DeviceBoard::publish(const DeviceSnapshot& snapshot) noexcept {
    const int target = newest_.load(std::memory_order_relaxed) == 0 ? 1 : 0;
    Page& page = page_[static_cast<std::size_t>(target)];
    const std::uint64_t version = page.version.load(std::memory_order_relaxed);
    page.version.store(version + 1);
    for (unsigned slot = 0; slot < pad_count; ++slot) {
        const PadInput& pad = snapshot.pad[slot];
        page.pad[slot].store(static_cast<std::uint32_t>(pad.buttons) << 16 | static_cast<std::uint32_t>(static_cast<std::uint8_t>(pad.x)) << 8 |
                             static_cast<std::uint32_t>(static_cast<std::uint8_t>(pad.y)));
    }
    page.flags.store(static_cast<std::uint32_t>(snapshot.attached) | (snapshot.layer ? 0x100u : 0u) | (snapshot.captured ? 0x200u : 0u));
    page.sequence.store(snapshot.sequence);
    page.time_ns.store(snapshot.time_ns);
    page.read_ns.store(snapshot.read_ns);
    page.version.store(version + 2);
    newest_.store(target);
}
DeviceBoard::Read DeviceBoard::read(DeviceSnapshot& out) const noexcept {
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        const int newest = newest_.load();
        if (newest < 0) return Read::none;
        const Page& page = page_[static_cast<std::size_t>(newest)];
        const std::uint64_t before = page.version.load();
        if (before & 1) continue;
        DeviceSnapshot copy;
        for (unsigned slot = 0; slot < pad_count; ++slot) {
            const std::uint32_t packed = page.pad[slot].load();
            copy.pad[slot].buttons = static_cast<std::uint16_t>(packed >> 16);
            copy.pad[slot].x = static_cast<std::int8_t>(static_cast<std::uint8_t>(packed >> 8));
            copy.pad[slot].y = static_cast<std::int8_t>(static_cast<std::uint8_t>(packed));
        }
        const std::uint32_t flags = page.flags.load();
        copy.attached = static_cast<std::uint8_t>(flags & 0x0Fu);
        copy.layer = (flags & 0x100u) != 0;
        copy.captured = (flags & 0x200u) != 0;
        copy.sequence = page.sequence.load();
        copy.time_ns = page.time_ns.load();
        copy.read_ns = page.read_ns.load();
        if (page.version.load() != before || newest_.load() != newest) continue;
        out = copy;
        return Read::fresh;
    }
    return Read::busy;
}

std::uint64_t LiveSource::clock() const noexcept { return clock_ ? clock_() : now_ns(); }

// The tick: the newest snapshot, whatever the producer is doing. Nothing here calls the device layer or takes a lock, unless
// the source has no producer of its own (a fixture), where the tick reads the devices itself first.
bool LiveSource::sample(std::uint64_t tick, Frame& out) {
    const unsigned slots = players();
    for (unsigned call = mutation_ == 7 ? 2 : 1; call > 0; --call) { // mutation 7 (tests): a second poll in the same tick
        ++polls_;
        if (!published_) produce();
        switch (board_.read(held_)) {
        case DeviceBoard::Read::fresh: have_ = true; break;
        case DeviceBoard::Read::busy: ++busy_reads_; break; // a publication was in flight every time: the tick keeps what it has
        case DeviceBoard::Read::none: break;
        }
    }
    const std::uint64_t now = clock();
    age_ns_ = have_ && now > held_.time_ns ? now - held_.time_ns : 0;
    if (!have_) {
        found_ = Found::none; // nothing was ever published: neutral
        ++unpublished_ticks_;
    } else if (age_ns_ > device_stale_ns) {
        found_ = Found::stale; // the producer has been held up for too long: neutral, until it publishes again
        ++stale_ticks_;
    } else {
        found_ = held_.sequence == used_sequence_ ? Found::repeated : Found::fresh; // repeated: the inputs hold their last value
        if (found_ == Found::repeated) ++repeated_ticks_;
        age_max_ns_ = std::max(age_max_ns_, age_ns_);
    }
    used_sequence_ = have_ ? held_.sequence : 0;
    no_layer_ = have_ && !held_.layer;
    const bool usable = have_ && held_.layer && found_ != Found::stale;
    std::array<PadInput, pad_count> pads{};
    for (unsigned index = 0; index < slots; ++index) {
        const unsigned port = ports_[index];
        const unsigned slot = mutation_ == 6 ? (index + 1) % slots : index; // mutation 6 (tests): the wrong slot for every port
        const bool present = !have_ || (held_.attached >> slot & 1u) != 0;
        detached_[port] = !present;
        if (!present) { ++detached_ticks_[port]; continue; } // a detached slot samples neutral, explicitly
        if (usable && tick != 0) pads[port] = held_.pad[slot]; // tick 0: the guest ignores the pads (stale branch); neutral keeps the tape canonical
    }
    FrameFields fields;
    fields.fresh = tick != 0;
    out = frame_of(fields, pads);
    return true;
}

// The producer: everything the frontend is asked, in one pass. It may block in any of these calls; the ticks do not notice.
void LiveSource::produce() noexcept {
    const unsigned slots = players();
    if (assignment_wanted_.exchange(false) && hooks_ && hooks_->request_assignment) hooks_->request_assignment(slots);
    DeviceSnapshot next;
    const std::uint64_t start = clock();
    next.layer = sampler_ && sampler_->sample(slots, next.pad.data());
    for (unsigned slot = 0; slot < slots && slot < pad_count; ++slot)
        if (hooks_ && hooks_->attached && !hooks_->attached(slot)) next.attached = static_cast<std::uint8_t>(next.attached & ~(1u << slot));
    next.captured = hooks_ && hooks_->captured && hooks_->captured();
    const std::uint64_t end = clock();
    next.time_ns = end;
    next.read_ns = end - start;
    next.sequence = publications_.load(std::memory_order_relaxed) + 1;
    board_.publish(next);
    publications_.store(next.sequence);
    if (next.read_ns > read_max_ns_.load(std::memory_order_relaxed)) read_max_ns_.store(next.read_ns);
    if (next.read_ns > device_slow_ns) slow_reads_.fetch_add(1);
    const std::uint64_t gap = last_publication_ns_ != 0 ? end - last_publication_ns_ : 0;
    if (gap > gap_max_ns_.load(std::memory_order_relaxed)) gap_max_ns_.store(gap);
    // A long read, or a long time in which this producer did not run at all, is said on the console with the wall clock (the
    // session's ticks did not wait for it: they held the inputs, and released them after 250 ms). A real session only.
    if (published_ && (next.read_ns >= device_report_ns || gap >= device_report_ns)) {
        if (next.read_ns >= device_report_ns)
            std::fprintf(stderr, "[devices] %s reading the controllers took %.0f ms on the main loop (the session's ticks did not wait)\n", wall_text().c_str(),
                         static_cast<double>(next.read_ns) / 1e6);
        else
            std::fprintf(stderr, "[devices] %s the main loop did not read the controllers for %.0f ms (the session's ticks did not wait)\n", wall_text().c_str(),
                         static_cast<double>(gap) / 1e6);
    }
    last_publication_ns_ = end;
    if (published_) refresh_texts(end);
}

// `ready` is asked for only before tick 0, and then in every pass; the descriptions change when a device does.
void LiveSource::refresh_texts(std::uint64_t now) noexcept {
    const bool asked = ready_wanted_.load() && !assignment_wanted_.load(); // never before the request reached the frontend
    if (!asked && texts_done_ && now - texts_at_ns_ < 250'000'000ull) return;
    texts_done_ = true;
    texts_at_ns_ = now;
    try {
        bool ok = true;
        std::string why;
        if (asked) ok = !hooks_ || !hooks_->ready || hooks_->ready(players(), why);
        std::array<std::string, pad_count> text;
        if (hooks_ && hooks_->describe)
            for (unsigned slot = 0; slot < players() && slot < pad_count; ++slot) text[slot] = hooks_->describe(slot);
        std::lock_guard guard(texts_lock_);
        if (asked) { ready_known_ = true; ready_ok_ = ok; ready_why_ = std::move(why); }
        device_text_ = std::move(text);
    } catch (...) { // out of memory: the tick keeps what it had
    }
}

void LiveSource::request_assignment() noexcept {
    if (!wants_assignment()) return;
    if (published_) assignment_wanted_.store(true);
    else hooks_->request_assignment(players());
}
bool LiveSource::ready(std::string& why) {
    if (!hooks_ || !hooks_->ready) return true;
    if (!published_) return hooks_->ready(players(), why);
    ready_wanted_.store(true);
    bool ok = false;
    if (!assignment_wanted_.load()) {
        std::unique_lock guard(texts_lock_, std::try_to_lock);
        if (guard.owns_lock() && ready_known_) { ok = ready_ok_; ready_why_seen_ = ready_why_; }
    }
    if (ok) { ready_wanted_.store(false); return true; }
    why = ready_why_seen_.empty() ? "waiting for the device layer" : ready_why_seen_;
    return false;
}
std::string LiveSource::describe(unsigned slot) {
    if (slot >= pad_count) return {};
    if (!published_) return hooks_ && hooks_->describe ? hooks_->describe(slot) : std::string();
    std::unique_lock guard(texts_lock_, std::try_to_lock);
    if (guard.owns_lock()) described_[slot] = device_text_[slot];
    return described_[slot];
}
LiveSource::Stats LiveSource::stats() const noexcept {
    Stats stats;
    stats.published = published_;
    stats.publications = publications_.load();
    stats.read_max_ns = read_max_ns_.load();
    stats.slow_reads = slow_reads_.load();
    stats.gap_max_ns = gap_max_ns_.load();
    stats.age_ns = age_ns_;
    stats.age_max_ns = age_max_ns_;
    stats.repeated_ticks = repeated_ticks_;
    stats.stale_ticks = stale_ticks_;
    stats.unpublished_ticks = unpublished_ticks_;
    stats.busy_reads = busy_reads_;
    stats.found = found_;
    stats.captured = have_ && held_.captured;
    return stats;
}

namespace {
class UltramodernSampler final : public DeviceSampler {
public:
    bool sample(unsigned count, PadInput* out) noexcept override {
        std::array<ultramodern::input::PadSample, pad_count> samples{};
        const bool ok = ultramodern::input::sample_pads(count, samples.data());
        for (unsigned index = 0; index < count && index < pad_count; ++index) out[index] = {samples[index].buttons, samples[index].x, samples[index].y};
        return ok;
    }
    bool available() noexcept override { return ultramodern::input::can_sample_pads(); }
};
} // namespace
std::unique_ptr<DeviceSampler> make_device_sampler() { return std::make_unique<UltramodernSampler>(); }
void set_device_hooks(const DeviceHooks* hooks) noexcept { S.device_hooks = hooks; }
void pump_devices() noexcept {
    if (LiveSource* source = S.pump.load(std::memory_order_acquire)) source->produce();
}
void note_device_event(bool added) noexcept { (added ? S.devices_added : S.devices_removed).fetch_add(1, std::memory_order_relaxed); }

bool requested() noexcept { return std::getenv("SK2_ROLLBACK_SESSION") != nullptr; }

void install(const Settings& requested_settings, std::unique_ptr<InputSource> source, const TestHooks* hooks) {
    if (S.installed) throw std::runtime_error("rollback session refused: installed twice");
    Settings settings = requested_settings;
    if (settings.net.enabled) { // the scheduler only needs to know which ports are somebody else's
        const unsigned humans = check_net(settings);
        for (unsigned port = 0; port < pad_count; ++port) {
            const int owner = settings.net.port_owner[port];
            settings.delay[port] = owner >= 0 && owner != static_cast<int>(settings.net.self) ? 1 : 0;
        }
        if (settings.live) settings.players = humans;
    }
    for (const auto delay : settings.delay)
        if (delay > max_delay) refuse("every delay must be 0.." + std::to_string(max_delay));
    if (settings.window < settings.max_delay() || settings.window > max_window)
        refuse("window must be " + std::to_string(settings.max_delay()) + ".." + std::to_string(max_window) +
               " (at least the largest delay)");
    if (settings.period_us < 0 || settings.period_us > max_period_us) refuse("period must be 0..1000000 microseconds");
    if (settings.max_catchup > 8) refuse("max catch-up must be 0..8");
    if (!settings.prologue.empty()) {
        unsigned players = 0;
        std::uint64_t frames = 0;
        if (!sk2::prologue::parse(settings.prologue, players, frames)) refuse("SK2_ROLLBACK_PROLOGUE must be battle:2..4, battle+:2..4 or frames:N");
        if (players == 0 && settings.live) refuse("SK2_ROLLBACK_PROLOGUE=frames:N needs a tape source (a live source has a prologue only by a script)");
        if (settings.start_paused) refuse("SK2_ROLLBACK_START_PAUSED is not available with a prologue");
    }
    if (settings.tape_out.empty()) refuse("SK2_ROLLBACK_TAPE_OUT is required (the committed tape)");
    if (settings.live) {
        if (settings.players < 2 || settings.players > 4) refuse("the live source needs 2..4 players (SK2_ROLLBACK_PLAYERS)");
        for (unsigned port = settings.players; port < pad_count; ++port)
            if (settings.delay[port] != 0)
                refuse("port " + std::to_string(port) + " is a CPU port with " + std::to_string(settings.players) + " players: its delay must be 0");
    } else if (settings.players != 0) {
        refuse("SK2_ROLLBACK_PLAYERS needs SK2_ROLLBACK_SOURCE=live");
    }
    if (!settings.log_path.empty()) {
        if (std::filesystem::exists(settings.log_path)) refuse("SK2_ROLLBACK_LOG already exists");
#ifdef _WIN32
        S.log = _wfopen(settings.log_path.c_str(), L"wbx");
#else
        S.log = std::fopen(settings.log_path.string().c_str(), "wbx");
#endif
        if (!S.log) refuse("SK2_ROLLBACK_LOG cannot be created: " + settings.log_path.string());
        S.log_writer = std::make_unique<sk2::LineWriter>([file = S.log](const std::string& lines) {
            std::fwrite(lines.data(), 1, lines.size(), file);
            std::fflush(file);
        });
    }
    S.settings = settings;
    S.net.enabled = settings.net.enabled;
    S.net.endpoints = static_cast<unsigned>(settings.net.peers.size());
    S.source = std::move(source);
    S.live = dynamic_cast<LiveSource*>(S.source.get());
    if (hooks) { S.hooks_copy = *hooks; S.hooks = &S.hooks_copy; }
    if (S.live && S.live->published()) S.pump.store(S.live, std::memory_order_release); // last: a producer reads the clock hook
    S.installed = true;
    S.state = State::off;
    log_header();
    step::session::set_hook(&hook);
}

// The environment's session, parsed and checked. False: none is asked for. `in_process`: the checks that look at this
// process (frame stepping and checkpointing must be on) are made at the point where start() always made them.
bool parse_environment(Settings& out, bool& lobby, bool in_process) {
    static const char* const names[] = {"SK2_ROLLBACK_DELAY", "SK2_ROLLBACK_WINDOW", "SK2_ROLLBACK_PERIOD_US",
        "SK2_ROLLBACK_SOURCE", "SK2_ROLLBACK_POLICY", "SK2_ROLLBACK_PREDICT_FROM", "SK2_ROLLBACK_MAX_CATCHUP",
        "SK2_ROLLBACK_TAPE_OUT", "SK2_ROLLBACK_START_PAUSED", "SK2_ROLLBACK_RING_MB", "SK2_ROLLBACK_LOG",
        "SK2_ROLLBACK_COMMIT_HASH_EVERY", "SK2_ROLLBACK_PLAYERS", "SK2_ROLLBACK_ASSIGN", "SK2_ROLLBACK_FEED", "SK2_ROLLBACK_STICK",
        "SK2_ROLLBACK_NET_BIND", "SK2_ROLLBACK_NET_PEERS", "SK2_ROLLBACK_NET_SELF", "SK2_ROLLBACK_NET_PORTS",
        "SK2_ROLLBACK_INPUT_DELAY", "SK2_ROLLBACK_NET_TIMEOUT_MS", "SK2_ROLLBACK_NET_IMPAIR", "SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS",
        "SK2_ROLLBACK_PROLOGUE", "SK2_ROLLBACK_NET_ROUTES", "SK2_ROLLBACK_NET_RELAY_SESSION"};
    static const char* const net_names[] = {"SK2_ROLLBACK_NET_BIND", "SK2_ROLLBACK_NET_PEERS", "SK2_ROLLBACK_NET_SELF",
        "SK2_ROLLBACK_NET_PORTS", "SK2_ROLLBACK_INPUT_DELAY", "SK2_ROLLBACK_COMMIT_HASH_EVERY", "SK2_ROLLBACK_NET_TIMEOUT_MS",
        "SK2_ROLLBACK_NET_IMPAIR", "SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS", "SK2_ROLLBACK_NET_ROUTES", "SK2_ROLLBACK_NET_RELAY_SESSION"};
    lobby = false;
    const char* flag = raw_env("SK2_ROLLBACK_SESSION");
    if (!flag) {
        for (const char* name : names)
            if (env(name)) refuse(std::string(name) + " needs SK2_ROLLBACK_SESSION=1");
        return false;
    }
    if (std::string_view(flag) != "1") refuse("SK2_ROLLBACK_SESSION must be 1");
    if (in_process && !step::enabled()) refuse("it requires SK2_FRAME_STEP=1");
    if (in_process && !ultramodern::checkpoint::enabled()) refuse("it requires SK2_CHECKPOINT=1");
    if (raw_env("SK2_INPUT_RECORD") || raw_env("SK2_INPUT_REPLAY"))
        refuse("it excludes SK2_INPUT_RECORD and SK2_INPUT_REPLAY (the session writes its own committed tape)");
    Settings settings;
    std::uint64_t value = 0;
    const char* source = env("SK2_ROLLBACK_SOURCE");
    if (!source) refuse("SK2_ROLLBACK_SOURCE is required (tape:<path> or live)");
    if (std::string_view(source) == "lobby") { // netplay mode: the frontend's lobby describes the session later, in code
        for (const char* name : names)
            if (std::string_view(name) != "SK2_ROLLBACK_SOURCE" && env(name)) refuse(std::string(name) + " has no meaning with SK2_ROLLBACK_SOURCE=lobby");
        lobby = true;
        return true;
    }
    const bool live = std::string_view(source) == "live";
    if (!live && (std::string_view(source).substr(0, 5) != "tape:" || std::string_view(source).size() == 5))
        refuse("SK2_ROLLBACK_SOURCE must be tape:<path> or live");
    settings.live = live;
    const char* feed = env("SK2_ROLLBACK_FEED");
    if (feed && std::string_view(feed) != "loopback" && std::string_view(feed) != "net") refuse("SK2_ROLLBACK_FEED must be loopback or net");
    const bool net_feed = feed && std::string_view(feed) == "net";
    if (!net_feed)
        for (const char* name : net_names)
            if (env(name)) refuse(std::string(name) + " needs SK2_ROLLBACK_FEED=net");
    if (live) {
        const char* players = env("SK2_ROLLBACK_PLAYERS");
        if (!players && !net_feed) refuse("SK2_ROLLBACK_SOURCE=live requires SK2_ROLLBACK_PLAYERS (2..4)");
        if (players) {
            if (!parse_unsigned(players, 2, 4, value)) refuse("SK2_ROLLBACK_PLAYERS must be 2..4");
            settings.players = static_cast<unsigned>(value);
        }
        settings.delay = {2, 2, 2, 2};
        for (unsigned port = settings.players; port < pad_count; ++port) settings.delay[port] = 0; // the default: CPU ports are local
        if (const char* assign = env("SK2_ROLLBACK_ASSIGN")) {
            if (std::string_view(assign) != "modal" && std::string_view(assign) != "mirror") refuse("SK2_ROLLBACK_ASSIGN must be modal or mirror");
            settings.assign_modal = std::string_view(assign) == "modal";
        }
        if (const char* stick = env("SK2_ROLLBACK_STICK")) {
            if (std::string_view(stick) == "canonical") refuse("SK2_ROLLBACK_STICK=canonical is not available in this build");
            if (std::string_view(stick) != "raw") refuse("SK2_ROLLBACK_STICK must be raw");
        }
    } else {
        for (const char* name : {"SK2_ROLLBACK_PLAYERS", "SK2_ROLLBACK_ASSIGN", "SK2_ROLLBACK_STICK"})
            if (env(name)) refuse(std::string(name) + " needs SK2_ROLLBACK_SOURCE=live");
        if (feed && !net_feed) refuse("SK2_ROLLBACK_FEED needs SK2_ROLLBACK_SOURCE=live");
    }
    if (net_feed) {
        auto& n = settings.net;
        n.enabled = true;
        if (env("SK2_ROLLBACK_DELAY"))
            refuse("SK2_ROLLBACK_DELAY has no meaning with SK2_ROLLBACK_FEED=net (a remote input arrives when the network delivers it; "
                   "see SK2_ROLLBACK_INPUT_DELAY)");
        const char* bind = env("SK2_ROLLBACK_NET_BIND");
        if (!bind) refuse("SK2_ROLLBACK_FEED=net requires SK2_ROLLBACK_NET_BIND (a.b.c.d:port)");
        if (!valid_address(bind)) refuse("SK2_ROLLBACK_NET_BIND must be a.b.c.d:port");
        n.bind = bind;
        const char* peers = env("SK2_ROLLBACK_NET_PEERS");
        if (!peers) refuse("SK2_ROLLBACK_FEED=net requires SK2_ROLLBACK_NET_PEERS (the address of every endpoint, in endpoint order)");
        n.peers = split(peers, ',');
        if (n.peers.size() < 2 || n.peers.size() > net::max_endpoints) refuse("SK2_ROLLBACK_NET_PEERS must list 2..4 endpoints (a.b.c.d:port,...)");
        const char* self = env("SK2_ROLLBACK_NET_SELF");
        if (!self || !parse_unsigned(self, 0, n.peers.size() - 1, value))
            refuse("SK2_ROLLBACK_NET_SELF must be 0.." + std::to_string(n.peers.size() - 1) + " (this endpoint's place in SK2_ROLLBACK_NET_PEERS)");
        n.self = static_cast<unsigned>(value);
        for (unsigned k = 0; k < n.peers.size(); ++k)
            if (!valid_address(n.peers[k]) && !(k == n.self && n.peers[k] == "-"))
                refuse("SK2_ROLLBACK_NET_PEERS: entry " + std::to_string(k) + " must be a.b.c.d:port");
        const char* ports = env("SK2_ROLLBACK_NET_PORTS");
        const auto owners = split(ports ? ports : "", ',');
        if (owners.size() != pad_count) refuse("SK2_ROLLBACK_NET_PORTS must name the owner of each of the four ports (o0,o1,o2,o3: an endpoint index or -)");
        for (unsigned port = 0; port < pad_count; ++port) {
            if (owners[port] == "-") n.port_owner[port] = -1;
            else if (owners[port].size() == 1 && owners[port][0] >= '0' && owners[port][0] <= '3') n.port_owner[port] = owners[port][0] - '0';
            else refuse("SK2_ROLLBACK_NET_PORTS must name the owner of each of the four ports (o0,o1,o2,o3: an endpoint index or -)");
        }
        if (const char* text = env("SK2_ROLLBACK_INPUT_DELAY")) {
            if (!parse_unsigned(text, 0, max_delay, value)) refuse("SK2_ROLLBACK_INPUT_DELAY must be 0.." + std::to_string(max_delay));
            n.input_delay = static_cast<unsigned>(value);
        }
        if (const char* text = env("SK2_ROLLBACK_COMMIT_HASH_EVERY")) {
            if (!parse_unsigned(text, 1, 255, value)) refuse("SK2_ROLLBACK_COMMIT_HASH_EVERY must be 1..255");
            n.hash_every = static_cast<unsigned>(value);
        }
        if (const char* text = env("SK2_ROLLBACK_NET_TIMEOUT_MS")) {
            if (!parse_unsigned(text, 1000, 60000, value)) refuse("SK2_ROLLBACK_NET_TIMEOUT_MS must be 1000..60000");
            n.timeout_ms = value;
        }
        if (const char* text = env("SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS")) {
            if (!parse_unsigned(text, 0, 600000, value)) refuse("SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS must be 0..600000");
            n.connect_timeout_ms = value;
        }
        if (const char* text = env("SK2_ROLLBACK_NET_IMPAIR")) {
            const auto parts = split(text, ',');
            double delay = 0, jitter = 0, loss = 0;
            if (parts.size() < 3 || parts.size() > 4 || !parse_number(parts[0], 2000, delay) || !parse_number(parts[1], 2000, jitter) ||
                !parse_number(parts[2], 90, loss) || (parts.size() == 4 && !parse_unsigned(parts[3].c_str(), 0, UINT64_MAX, value)))
                refuse("SK2_ROLLBACK_NET_IMPAIR must be delay_ms,jitter_ms,loss_percent[,seed] (0..2000, 0..2000, 0..90)");
            n.impair = true;
            n.impair_delay_us = static_cast<std::uint64_t>(delay * 1000.0);
            n.impair_jitter_us = static_cast<std::uint64_t>(jitter * 1000.0);
            n.impair_loss = loss / 100.0;
            n.impair_seed = parts.size() == 4 ? value : 1 + n.self;
        }
        if (const char* text = env("SK2_ROLLBACK_NET_ROUTES")) {
            net::Routes routes;
            if (!net::parse_routes(text, static_cast<unsigned>(n.peers.size()), routes))
                refuse("SK2_ROLLBACK_NET_ROUTES must list the pairs of endpoints that talk through endpoint 0, like 1-2 or 1-2,1-3,2-3 (endpoints 1.." +
                       std::to_string(n.peers.size() - 1) + " of this session), or - for none");
            n.routes = routes.any() ? net::to_text(routes, static_cast<unsigned>(n.peers.size())) : std::string();
        }
        if (const char* text = env("SK2_ROLLBACK_NET_RELAY_SESSION")) {
            if (!parse_unsigned(text, 1, 0xFFFFFFFFull, value)) refuse("SK2_ROLLBACK_NET_RELAY_SESSION must be 1..4294967295 (the same number on every endpoint)");
            n.relay_session = static_cast<std::uint32_t>(value);
        }
        if (const char* text = env("SK2_NET_TEST_BLOCK")) {
            std::uint8_t mask = 0;
            if (!net::parse_endpoints(text, mask) || ((mask >> n.self) & 1u) != 0 || (mask >> n.peers.size()) != 0)
                refuse("SK2_NET_TEST_BLOCK must list other endpoints of this session, like 2 or 1,3 (a test hook: nothing goes to them directly)");
            n.test_block = mask;
        }
    }
    if (const char* text = env("SK2_ROLLBACK_DELAY")) {
        std::string error;
        if (!parse_delays(text, settings.delay, error)) refuse("SK2_ROLLBACK_DELAY: " + error);
    }
    settings.window = std::max(settings.max_delay(), 8u);
    if (const char* text = env("SK2_ROLLBACK_WINDOW")) {
        if (!parse_unsigned(text, 0, max_window, value)) refuse("SK2_ROLLBACK_WINDOW must be 0.." + std::to_string(max_window));
        settings.window = static_cast<unsigned>(value);
    }
    if (const char* text = env("SK2_ROLLBACK_PERIOD_US")) {
        if (!parse_unsigned(text, 0, max_period_us, value)) refuse("SK2_ROLLBACK_PERIOD_US must be 0..1000000");
        settings.period_us = static_cast<std::int64_t>(value);
    }
    if (live && settings.period_us == 0) refuse("SK2_ROLLBACK_SOURCE=live needs a paced session (SK2_ROLLBACK_PERIOD_US > 0): a device is read once per real-time tick");
    if (const char* text = env("SK2_ROLLBACK_PREDICT_FROM")) {
        if (!parse_unsigned(text, 0, 1'000'000'000, value)) refuse("SK2_ROLLBACK_PREDICT_FROM must be an unsigned integer");
        settings.predict_from = value;
    }
    if (const char* text = env("SK2_ROLLBACK_MAX_CATCHUP")) {
        if (!parse_unsigned(text, 0, 8, value)) refuse("SK2_ROLLBACK_MAX_CATCHUP must be 0..8");
        settings.max_catchup = static_cast<unsigned>(value);
    }
    if (const char* text = env("SK2_ROLLBACK_START_PAUSED")) {
        if (std::string_view(text) != "0" && std::string_view(text) != "1") refuse("SK2_ROLLBACK_START_PAUSED must be 0 or 1");
        settings.start_paused = std::string_view(text) == "1";
    }
    if (const char* text = env("SK2_ROLLBACK_POLICY"); text && std::string_view(text) != "repeat-last")
        refuse("SK2_ROLLBACK_POLICY must be repeat-last");
    if (const char* text = env("SK2_ROLLBACK_RING_MB")) {
        if (!parse_unsigned(text, 1, 1u << 20, value)) refuse("SK2_ROLLBACK_RING_MB must be a positive integer");
        settings.ring_cap_mb = value;
    }
    const char* tape_out = env("SK2_ROLLBACK_TAPE_OUT");
    if (!tape_out) refuse("SK2_ROLLBACK_TAPE_OUT is required (the committed tape)");
    settings.tape_out = tape_out;
    if (std::filesystem::exists(settings.tape_out)) refuse("SK2_ROLLBACK_TAPE_OUT already exists");
    if (const char* log = env("SK2_ROLLBACK_LOG")) settings.log_path = log;
    if (const char* text = env("SK2_ROLLBACK_PROLOGUE")) settings.prologue = text;
    if (!live) {
        settings.source_tape = std::string(source + 5);
        if (!std::filesystem::is_regular_file(settings.source_tape)) refuse("SK2_ROLLBACK_SOURCE tape does not exist: " + settings.source_tape.string());
    }
    if (settings.period_us == 0 && settings.start_paused) refuse("SK2_ROLLBACK_START_PAUSED needs a paced session (PERIOD_US > 0)");
    out = settings;
    return true;
}

bool settings_from(const std::function<const char*(const char*)>& get, Settings& settings, bool& lobby) {
    struct Scope { // the parser reads through env(): point it at `get` for the duration
        explicit Scope(const std::function<const char*(const char*)>* source) { env_source = source; }
        ~Scope() { env_source = nullptr; }
    } scope(&get);
    return parse_environment(settings, lobby, false);
}

void start() {
    Settings settings;
    bool lobby = false;
    if (!parse_environment(settings, lobby, true)) return;
    if (lobby) { S.awaiting = true; return; }
    install(settings, nullptr, nullptr);
}

bool awaiting_configuration() noexcept { return S.awaiting && !S.installed; }
void configure(const Settings& settings) {
    if (!S.awaiting) refuse("a session can be configured in code only with SK2_ROLLBACK_SOURCE=lobby");
    if (S.installed) refuse("the session is configured already");
    if (!step::enabled()) refuse("it requires SK2_FRAME_STEP=1");
    if (!ultramodern::checkpoint::enabled()) refuse("it requires SK2_CHECKPOINT=1");
    if (!settings.tape_out.empty() && std::filesystem::exists(settings.tape_out)) refuse("SK2_ROLLBACK_TAPE_OUT already exists");
    install(settings, nullptr, nullptr);
}

void adopt_link(std::unique_ptr<net::UdpLink> link) noexcept { S.adopted_link = std::move(link); }

std::vector<std::pair<std::string, std::string>> lobby_environment(const net::LobbyStart& start, unsigned self, std::uint16_t local_port,
                                                                  const std::filesystem::path& run_folder, const std::filesystem::path& test_tape) {
    std::string peers, ports;
    for (unsigned k = 0; k < start.members; ++k) peers += std::string(k ? "," : "") + (k == self ? std::string("-") : net::to_text(start.address[k]));
    for (unsigned port = 0; port < pad_count; ++port)
        ports += std::string(port ? "," : "") + (start.port_owner[port] < 0 ? std::string("-") : std::to_string(start.port_owner[port]));
    std::vector<std::pair<std::string, std::string>> out{
        {"SK2_ROLLBACK_SESSION", "1"},
        {"SK2_ROLLBACK_SOURCE", test_tape.empty() ? std::string("live") : "tape:" + test_tape.string()},
        {"SK2_ROLLBACK_FEED", "net"},
        {"SK2_ROLLBACK_NET_BIND", "0.0.0.0:" + std::to_string(local_port)},
        {"SK2_ROLLBACK_NET_PEERS", peers},
        {"SK2_ROLLBACK_NET_SELF", std::to_string(self)},
        {"SK2_ROLLBACK_NET_PORTS", ports},
        {"SK2_ROLLBACK_INPUT_DELAY", std::to_string(start.input_delay)},
        {"SK2_ROLLBACK_COMMIT_HASH_EVERY", std::to_string(start.hash_every)},
        {"SK2_ROLLBACK_NET_TIMEOUT_MS", std::to_string(start.timeout_ms)},
        {"SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS", std::to_string(start.connect_timeout_ms)},
        {"SK2_ROLLBACK_PERIOD_US", std::to_string(start.period_us)},
        {"SK2_ROLLBACK_WINDOW", std::to_string(start.window)},
        {"SK2_ROLLBACK_TAPE_OUT", (run_folder / "session.tape").string()},
        {"SK2_ROLLBACK_LOG", (run_folder / "session.log").string()},
    };
    if (!start.prologue.empty()) out.emplace_back("SK2_ROLLBACK_PROLOGUE", start.prologue);
    if (start.any_build) out.emplace_back("SK2_INPUT_ALLOW_BUILD_DIFFERENCE", "1"); // the lobby's decision, as a command line can say it
    if (start.routes.any()) {
        out.emplace_back("SK2_ROLLBACK_NET_ROUTES", net::to_text(start.routes, start.members));
        out.emplace_back("SK2_ROLLBACK_NET_RELAY_SESSION", std::to_string(start.nonce));
    }
    return out;
}

Settings settings_for_lobby(const net::LobbyStart& start, unsigned self, std::uint16_t local_port, const std::filesystem::path& run_folder,
                            const std::filesystem::path& test_tape, const RoomSeat* room) {
    Settings settings;
    settings.live = test_tape.empty();
    if (settings.live) settings.delay = {0, 0, 0, 0}; // as the environment's live default with no player count; install() derives the rest
    else settings.source_tape = test_tape;
    settings.window = start.window;
    settings.period_us = start.period_us;
    settings.tape_out = run_folder / "session.tape";
    settings.log_path = run_folder / "session.log";
    settings.prologue = start.prologue;
    auto& n = settings.net;
    n.enabled = true;
    n.bind = "0.0.0.0:" + std::to_string(local_port);
    for (unsigned k = 0; k < start.members; ++k) n.peers.push_back(k == self ? std::string("-") : net::to_text(start.address[k]));
    n.self = self;
    for (unsigned port = 0; port < pad_count; ++port) n.port_owner[port] = start.port_owner[port];
    n.input_delay = start.input_delay;
    n.hash_every = start.hash_every;
    n.timeout_ms = start.timeout_ms;
    n.connect_timeout_ms = start.connect_timeout_ms;
    n.any_build = start.any_build; // the lobby's decision; begin() adds this machine's own override
    if (start.routes.any()) {
        n.routes = net::to_text(start.routes, start.members);
        n.relay_session = start.nonce;
    }
    if (room != nullptr) { // a lobby in a room: the routes are pairs through the relay server
        n.server = room->server;
        n.server_token = room->token;
        n.server_slot = room->slot;
        n.relay_session = 0;
    }
    return settings;
}

// The prologue of this session: its length, and its frames when the id names a script. A tape source must begin with the
// script (the authored battle tapes do: that is where the scripts come from). False with `error` set.
bool prepare_prologue(std::string& error) {
    S.prologue_frames = 0;
    S.script.clear();
    const std::string& id = S.settings.prologue;
    if (id.empty()) return true;
    unsigned players = 0;
    std::uint64_t frames = 0;
    if (!sk2::prologue::parse(id, players, frames)) { error = "rollback session: the prologue must be battle:2..4, battle+:2..4 or frames:N"; return false; }
    if (players == 0) {
        if (S.live) { error = "rollback session: the prologue frames:N needs a tape source"; return false; }
        S.prologue_frames = frames;
    } else {
        S.script = sk2::prologue::script(id);
        S.prologue_frames = S.script.size();
        for (std::uint64_t frame = 0; !S.live && frame < S.prologue_frames; ++frame) {
            Frame tape;
            if (!S.source->sample(frame, tape) || !sk2::prologue::same(tape, S.script[static_cast<std::size_t>(frame)])) {
                error = "rollback session: the source tape does not begin with the " + id + " prologue (first difference at frame " + std::to_string(frame) + ")";
                return false;
            }
        }
    }
    if (S.source->total() != UINT64_MAX && S.source->total() < S.prologue_frames) {
        error = "rollback session: the source has " + std::to_string(S.source->total()) + " frames, the prologue " + std::to_string(S.prologue_frames);
        return false;
    }
    return true;
}

bool begin_installed(const sk2::input::Identity& identity, std::uint16_t start_tick, std::string& error) {
    if (!S.installed || !S.source) { error = "rollback session has no input source"; return false; }
    if (S.begun) { error = "rollback session already started"; return false; }
    if (!prepare_prologue(error)) return false;
    S.net.local_next = S.net.hash_next = S.prologue_frames; // the first frame the transport carries
    Params params;
    params.delay = S.settings.delay;
    params.window = S.settings.window;
    params.predict_from = S.settings.predict_from;
    params.max_catchup = S.settings.max_catchup;
    params.total = S.source->total();
    params.mutation = S.hooks ? S.hooks->mutation : 0;
    S.scheduler = std::make_unique<LocalScheduler>(params, S.host, S.history);
    if (S.net.enabled && !net_begin(identity, start_tick, error)) { // before the committed tape is created: a refused bind leaves no file
        S.net.endpoint.reset();
        S.net.room.reset();
        S.net.relay_pump.reset();
        S.net.relay.reset();
        S.net.impaired.reset();
        S.net.udp.reset();
        S.scheduler.reset();
        return false;
    }
    if (!sk2::input::start_session(S.settings.tape_out, identity, start_tick, &S.history)) {
        error = std::string(sk2::input::error());
        net_close();
        S.scheduler.reset();
        return false;
    }
    if (S.live && view::own()) {
        // install() maps remote ports to nonzero delay on both feeds. Unowned CPU ports also have zero
        // delay, so count only the human slots that this endpoint actually samples.
        unsigned locals = 0;
        for (unsigned port = 0; port < S.settings.players; ++port)
            if (S.settings.delay[port] == 0 && S.live->slot_of(port) >= 0) locals |= 1u << port;
        S.spectator.start(locals, view::get().port);
    }
    S.begun = true;
    S.state = State::boot;
    publish_status();
    return true;
}

std::string executable_item(const std::string& build_hash, const std::string& build_version) { return "build " + build_hash + " " + build_version; }

bool begin(const sk2::input::Identity& identity, std::uint16_t start_tick, bool allow_build_difference, std::string& error) {
    if (!S.installed) { error = "rollback session is not installed"; return false; }
    // A lobby's START may have said it already (settings_for_lobby()); the environment's override adds to that, never takes it away.
    if (S.net.enabled) S.settings.net.any_build = S.settings.net.any_build || allow_build_difference;
    if (!S.source) {
        if (S.settings.live) {
            // The devices are read by the frontend's main loop (pump_devices()); the ticks only copy what it published.
            auto sampler = make_device_sampler();
            if (!sampler->available()) { // no `get_input` callback: there is no device layer to read
                error = "the live input source needs the host's input callbacks, and none are registered";
                return false;
            }
            if (S.net.enabled) S.source = std::make_unique<LiveSource>(net_local_ports(), std::move(sampler), S.device_hooks, 0u, true);
            else S.source = std::make_unique<LiveSource>(S.settings.players, std::move(sampler), S.device_hooks, 0u, true);
            S.live = static_cast<LiveSource*>(S.source.get());
            S.pump.store(S.live, std::memory_order_release);
        } else {
            std::vector<Frame> frames;
            if (!sk2::input::load_tape(S.settings.source_tape, identity, allow_build_difference, start_tick, frames, error)) {
                error = "rollback session source: " + error;
                return false;
            }
            S.source = std::make_unique<ScriptedSource>(std::move(frames));
        }
    }
    return begin_installed(identity, start_tick, error);
}

void finalize() noexcept {
    if (!S.begun || S.finalized) { close_log(); return; }
    S.finalized = true;
    S.spectator.clear();
    try {
        if (S.net.enabled) {
            // Only what every port confirmed is on the committed tape (the peers hold exactly the same records up to the frame
            // they committed); a local sample that the peers may never have received is not appended. The peers are told.
            net_close();
            S.net.relay_pump.reset(); // the host stops passing datagrams on: its session is over, and with it everybody's
        } else {
            // The unconfirmed truths of the ticks that ran are appended too (the scripted source knows them), so the committed
            // tape holds every input the session served the guest a frame for.
            for (auto frame = S.scheduler ? S.scheduler->committed() : 0; frame < S.sampled.size(); ++frame)
                if (!sk2::input::session_commit(S.sampled[static_cast<std::size_t>(frame)])) break;
        }
        if (S.state != State::done && S.state != State::halted) S.state = State::stopped;
        publish_status();
    } catch (...) {
    }
    close_log();
}

bool active() noexcept { return S.installed; }

void set_hold_refusal(bool hold) noexcept { S.hold_refusal = hold; }
bool hold_refusal(const std::string& error) {
    if (!S.installed || !S.hold_refusal || !S.settings.live || S.begun) return false;
    S.error = error;
    S.error_kind = "start";
    S.state = State::halted; // never begun: the hook does nothing, no tape exists, the frontend shows the reason
    publish_status();
    return true;
}

Status status() {
    std::lock_guard guard(S.status_lock);
    return S.status;
}

void request_pause() noexcept {
    S.resume_requested.store(false);
    S.pause_requested.store(true);
    step::wake();
}

void request_resume() noexcept {
    S.pause_requested.store(false);
    S.resume_requested.store(true);
    step::wake();
}

} // namespace sk2::rollback
