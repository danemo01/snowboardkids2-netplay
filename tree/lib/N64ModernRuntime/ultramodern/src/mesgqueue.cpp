#include <array>
#include <atomic>
#include <bitset>
#include <optional>
#include <algorithm>
#include <tuple>
#include <thread>
#include <cstring>
#include <utility>
#include <vector>

#include "blockingconcurrentqueue.h"

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/message_observer.hpp"
#include "ultramodern/scheduler_observer.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/checkpoint.hpp"

namespace {
constexpr std::size_t registry_capacity = 4096;
struct QueueLifetime {
    std::atomic<std::uint32_t> address{0};
    std::atomic<std::uint64_t> generation{0};
};
std::array<QueueLifetime, registry_capacity> queue_lifetimes{};
std::atomic<bool> registry_overflow{false};
std::atomic<std::uint64_t> correlation{0};
ultramodern::MessageDeliveryObserver observer = nullptr;
void* observer_context = nullptr;
thread_local ultramodern::MessageProducerIdentity producer_identity{};
// Message numbering state. A producer thread reaches its ultramodern::MessageCounters only through own_counters(): a
// guest's lives in its UltraThreadContext and each native producer role has one shared instance, so
// frame_step::message_state_save/restore can snapshot and rewind all of them. A thread bound to neither (the entrypoint
// thread, non-game helpers) falls back to a thread-local instance that no checkpoint sees.
constexpr std::size_t native_role_count = 6; // indexed by MessageProducerRole
std::array<ultramodern::MessageCounters, native_role_count> native_counters{};
thread_local ultramodern::MessageCounters fallback_counters;
thread_local ultramodern::MessageCounters* bound_counters = nullptr;
ultramodern::MessageCounters& own_counters() noexcept { return bound_counters ? *bound_counters : fallback_counters; }
// Canonical VI/AI/timer numbering in step mode, indexed by EventMessageSource; written only by idle (advance_vi, advance_timers).
std::array<std::uint64_t, 7> canonical_requests{};
// Thread generation per guest id (osCreateThread); written only by the guest baton owner.
struct ThreadGeneration {
    std::int32_t id = 0;
    std::uint64_t generation = 0;
};
std::array<ThreadGeneration, registry_capacity> thread_generations{};
thread_local ultramodern::MessageDeliveryContext active_drain_context = ultramodern::MessageDeliveryContext::drain;
std::uint64_t drain_ordinal = 0; // Guest execution baton serializes consumers.

bool tracking() noexcept { return observer || ultramodern::scheduler_observer_enabled() || ultramodern::frame_step::enabled(); }

std::uint64_t queue_generation(std::uint32_t address, bool create = false) {
    if (!tracking() || address == 0) return 0;
    const auto start = (address >> 2) % registry_capacity;
    for (std::size_t n = 0; n < registry_capacity; ++n) {
        auto& slot = queue_lifetimes[(start + n) % registry_capacity];
        const auto key = slot.address.load(std::memory_order_acquire);
        if (key == address) {
            if (create) return slot.generation.fetch_add(1, std::memory_order_release) + 1;
            return slot.generation.load(std::memory_order_acquire);
        }
        if (key == 0) {
            if (!create) return 0;
            // Only the serialized guest consumer creates entries; native
            // producers acquire published metadata, never guest memory.
            slot.generation.store(1, std::memory_order_relaxed);
            slot.address.store(address, std::memory_order_release);
            return 1;
        }
    }
    registry_overflow.store(true, std::memory_order_relaxed);
    if (ultramodern::frame_step::enabled()) ultramodern::frame_step::fail("frame-step queue lifetime registry exhausted");
    return 0;
}
struct OsCall {
    bool observing = tracking();
    std::uint64_t previous = 0;
    ultramodern::MessageDeliveryContext previous_context = ultramodern::MessageDeliveryContext::drain;
    ultramodern::SchedulerExecution previous_execution{};
    explicit OsCall(ultramodern::MessageDeliveryContext context, std::uint32_t queue) {
        if (!observing) return;
        auto& counters = own_counters();
        previous = counters.active_os_call;
        previous_context = active_drain_context;
        counters.active_os_call = ++counters.os_ordinal;
        active_drain_context = context;
        if (ultramodern::scheduler_observer_enabled()) {
            previous_execution = ultramodern::scheduler_execution();
            auto execution = previous_execution;
            execution.api = context == ultramodern::MessageDeliveryContext::drain_recv ? ultramodern::SchedulerApi::recv :
                context == ultramodern::MessageDeliveryContext::drain_jam ? ultramodern::SchedulerApi::jam : ultramodern::SchedulerApi::send;
            execution.requested_queue = queue;
            execution.os_call = counters.active_os_call;
            ultramodern::scheduler_set_execution(execution);
        }
    }
    ~OsCall() {
        if (!observing) return;
        own_counters().active_os_call = previous;
        active_drain_context = previous_context;
        if (ultramodern::scheduler_observer_enabled()) ultramodern::scheduler_set_execution(previous_execution);
    }
};

struct DrainScope {
    std::uint64_t ordinal = tracking() ? ++drain_ordinal : 0;
    std::uint64_t count = 0;
    DrainScope() {
        if (!ultramodern::scheduler_observer_enabled()) return;
        ultramodern::scheduler_set_drain(ordinal);
        ultramodern::emit_scheduler_event({ultramodern::SchedulerEventKind::drain_begin});
    }
    ~DrainScope() {
        if (!ultramodern::scheduler_observer_enabled()) return;
        ultramodern::SchedulerEvent event{ultramodern::SchedulerEventKind::drain_end};
        event.count = count;
        ultramodern::emit_scheduler_event(event);
    }
};

ultramodern::MessageProducerIdentity thread_identity(OSThread* thread) noexcept {
    return {ultramodern::MessageProducerRole::guest, thread->id,
        thread->context ? thread->context->message_generation : 0};
}

void observe_queue(ultramodern::SchedulerEventKind kind, std::uint32_t queue, OSMesgQueue* mq,
                   std::uint32_t message, std::int32_t before, bool jam = false,
                   const ultramodern::MessageOrigin* origin = nullptr, bool requeue = false,
                   ultramodern::MessageProducerIdentity peer = {}) noexcept {
    ultramodern::SchedulerEvent event{kind};
    event.queue = queue;
    event.queue_generation = queue_generation(queue);
    event.message = message;
    event.occupancy_before = before;
    event.occupancy_after = mq->validCount;
    event.capacity = mq->msgCount;
    event.jam = jam;
    event.requeue = requeue;
    event.peer = peer;
    if (origin) event.origin = *origin;
    ultramodern::emit_scheduler_event(event);
}
} // namespace

void ultramodern::set_message_delivery_observer(MessageDeliveryObserver callback, void* context) noexcept {
    observer = callback;
    observer_context = context;
}

bool ultramodern::message_observer_overflowed() noexcept {
    return registry_overflow.load(std::memory_order_relaxed);
}

void ultramodern::set_message_producer_identity(MessageProducerIdentity identity, MessageCounters* counters) noexcept {
    producer_identity = identity;
    if (!counters && identity.role != MessageProducerRole::unknown && identity.role != MessageProducerRole::guest)
        counters = &native_counters[static_cast<std::size_t>(identity.role)];
    bound_counters = counters;
    // A native role's instance is read by idle at paused frontiers and its thread starts without synchronising with idle
    // (nothing waits for the VI thread), so a fresh instance is never overwritten with the zeros it already holds.
    auto& own = own_counters();
    if (own.request || own.os_ordinal || own.active_os_call) own = {};
    if (ultramodern::scheduler_observer_enabled()) ultramodern::scheduler_set_identity(identity);
}

// Parked-site audit (see frame_step.hpp). Each guest records only its own park, so idle never walks RDRAM chains to
// find it or races a thread-local. os_ordinal counts this thread's OS message calls, which ties a hook stamp to the
// one call that follows it.
static ultramodern::frame_step::ParkRecord* own_park_record(RDRAM_ARG1) noexcept {
    const auto self = ultramodern::this_thread();
    if (self == NULLPTR) return nullptr;
    auto* context = TO_PTR(OSThread, self)->context;
    return context ? &context->park : nullptr;
}

void ultramodern::frame_step::site_audit_stamp(RDRAM_ARG std::uint32_t site, bool deep) noexcept {
    if (!site_audit_enabled()) return;
    if (auto* park = own_park_record(PASS_RDRAM1)) {
        park->stamp = site;
        park->stamp_deep = deep;
        park->stamp_ordinal = own_counters().os_ordinal;
    }
}

void ultramodern::frame_step::site_audit_park(RDRAM_ARG ParkKind kind, PTR(OSMesgQueue) queue, std::uint32_t arg5) noexcept {
    if (!site_audit_enabled()) return;
    auto* park = own_park_record(PASS_RDRAM1);
    if (!park) return;
    // A stamp belongs to the OS message call right after it (ordinal + 1), or to an admission wait reached with no
    // OS call in between. Re-evaluated on every park of the same call; a later call never matches.
    const bool message_call = kind != ParkKind::admission;
    const bool stamped = park->stamp != 0 && park->stamp_ordinal + (message_call ? 1 : 0) == own_counters().os_ordinal;
    park->kind = kind;
    park->queue = queue;
    park->arg5 = arg5;
    park->arg6 = message_call ? OS_MESG_BLOCK : 0;
    park->site = stamped ? park->stamp : 0;
    park->deep = stamped && park->stamp_deep;
}

void ultramodern::frame_step::site_audit_unpark(RDRAM_ARG1) noexcept {
    if (!site_audit_enabled()) return;
    if (auto* park = own_park_record(PASS_RDRAM1)) {
        park->kind = ParkKind::unknown;
        park->queue = NULLPTR;
        park->arg5 = park->arg6 = park->site = 0;
        park->deep = false;
    }
}

// Checkpoint restore (see ultramodern/checkpoint.hpp). A rewound thread re-enters its entry function, whose generated
// dispatch calls take_resume_site and jumps to the label ahead of its parked call. The RDRAM blocked chain was already
// restored, so that one call must park without touching the chain and hand the baton straight back to idle.
namespace {
thread_local std::uint32_t resume_site_tls = 0;
thread_local bool resuming_tls = false, restored_armed = false;
thread_local std::uint64_t restored_ordinal = 0;
PTR(OSThread) restore_idle = NULLPTR;
}
void ultramodern::frame_step::begin_resume(std::uint32_t site) noexcept {
    resume_site_tls = site;
    resuming_tls = true;
    restored_armed = false;
}
bool ultramodern::frame_step::resuming() noexcept { return resuming_tls; }
std::uint32_t ultramodern::frame_step::take_resume_site() noexcept {
    if (!resuming_tls) return 0;
    resuming_tls = false;
    restored_armed = true;
    restored_ordinal = own_counters().os_ordinal;
    return resume_site_tls;
}
// Same ordinal rule as the site stamp: the OS message call right after the dispatch (ordinal + 1), or an admission wait
// reached with no OS call in between.
bool ultramodern::frame_step::take_restored_park(bool message_call) noexcept {
    if (!restored_armed || restored_ordinal + (message_call ? 1 : 0) != own_counters().os_ordinal) return false;
    restored_armed = false;
    return true;
}
void ultramodern::frame_step::set_restore_idle(PTR(OSThread) idle) noexcept { restore_idle = idle; }
void ultramodern::frame_step::restored_park_ack(RDRAM_ARG1) {
    ultramodern::resume_thread_and_wait(PASS_RDRAM TO_PTR(OSThread, restore_idle));
}
// Checkpoint `message_queues` domain: everything that numbers a message or an OS call, so a restored branch numbers them
// exactly as the original did. Blob, in order: the queue lifetime registry; the canonical VI/AI/timer request counters;
// the MessageCounters of each native producer role (vi, sp_task, gfx, timer); the used prefix of the thread generation
// registry; then one entry per registered guest context, sorted by OSThread address.
//
// A guest parked inside a blocking OS call has already counted that call (os_ordinal, active_os_call) and, for a send, its
// message (request). The restored thread re-executes the call from its dispatch label, so the values saved for it are
// those from before the call and the re-executed call takes the same ordinal and request number as the original. They are
// written here, by idle in the domain phase, before any rewound guest runs again: take_resume_site copies os_ordinal as
// the thread re-enters, and take_restored_park compares that copy with the ordinal of the call it re-executes.
//
// Thread safety: both functions run on idle at a paused frontier with every other guest parked. A guest wrote its
// MessageCounters while it held the baton, and every baton hand-off is a semaphore release/acquire pair. A native producer
// (sp_task, gfx) writes its counters only between submission of a task and that task's task_retired(); a paused frontier
// has no outstanding task, and idle's acquire of that count orders every such write before these reads. The native
// thread's next access follows a task submitted by a guest after the restore, through the queue that hands it the task.
namespace {
constexpr std::array<ultramodern::MessageProducerRole, 4> native_roles{
    ultramodern::MessageProducerRole::vi, ultramodern::MessageProducerRole::sp_task,
    ultramodern::MessageProducerRole::gfx, ultramodern::MessageProducerRole::timer};
void put_counters(ultramodern::checkpoint::BlobWriter& writer, const ultramodern::MessageCounters& value) {
    writer.put(value.request);
    writer.put(value.os_ordinal);
    writer.put(value.active_os_call);
}
bool get_counters(ultramodern::checkpoint::BlobReader& reader, ultramodern::MessageCounters& value) {
    return reader.get(value.request) && reader.get(value.os_ordinal) && reader.get(value.active_os_call);
}
struct GuestCounters {
    PTR(OSThread) thread = NULLPTR;
    ultramodern::MessageCounters counters;
};
std::uint64_t before_call(std::uint64_t value, bool in_call) noexcept { return in_call && value ? value - 1 : value; }
} // namespace
void ultramodern::frame_step::message_state_save(std::vector<std::uint8_t>& blob) {
    checkpoint::BlobWriter writer(blob);
    for (const auto& slot : queue_lifetimes) {
        writer.put(slot.address.load(std::memory_order_acquire));
        writer.put(slot.generation.load(std::memory_order_acquire));
    }
    for (const auto value : canonical_requests) writer.put(value);
    for (const auto role : native_roles) put_counters(writer, native_counters[static_cast<std::size_t>(role)]);
    std::uint32_t used = 0;
    while (used < thread_generations.size() && thread_generations[used].generation) ++used;
    writer.put(used);
    for (std::uint32_t index = 0; index < used; ++index) {
        writer.put(thread_generations[index].id);
        writer.put(thread_generations[index].generation);
    }
    std::vector<GuestCounters> guests;
    for (const auto* context : thread_contexts()) {
        if (!context || context->park.thread == NULLPTR) continue;
        const auto kind = context->park.kind;
        const bool receiving = kind == ParkKind::recv, sending = kind == ParkKind::send || kind == ParkKind::jam;
        GuestCounters guest;
        guest.thread = context->park.thread;
        guest.counters.request = before_call(context->message_counters.request, sending);
        guest.counters.os_ordinal = before_call(context->message_counters.os_ordinal, receiving || sending);
        guest.counters.active_os_call = receiving || sending ? 0 : context->message_counters.active_os_call;
        guests.push_back(guest);
    }
    std::sort(guests.begin(), guests.end(), [](const GuestCounters& a, const GuestCounters& b) { return a.thread < b.thread; });
    writer.put(static_cast<std::uint32_t>(guests.size()));
    for (const auto& guest : guests) {
        writer.put(guest.thread);
        put_counters(writer, guest.counters);
    }
}
bool ultramodern::frame_step::message_state_restore(const std::vector<std::uint8_t>& blob) {
    // Parse everything first: a malformed blob changes nothing.
    checkpoint::BlobReader reader(blob);
    std::vector<std::pair<std::uint32_t, std::uint64_t>> lifetimes(queue_lifetimes.size());
    for (auto& [address, generation] : lifetimes) if (!reader.get(address) || !reader.get(generation)) return false;
    std::array<std::uint64_t, 7> canonical{};
    for (auto& value : canonical) if (!reader.get(value)) return false;
    std::array<MessageCounters, native_roles.size()> natives{};
    for (auto& value : natives) if (!get_counters(reader, value)) return false;
    std::uint32_t used = 0;
    if (!reader.get(used) || used > thread_generations.size()) return false;
    std::vector<ThreadGeneration> generations(used);
    for (auto& entry : generations) if (!reader.get(entry.id) || !reader.get(entry.generation)) return false;
    std::uint32_t count = 0;
    if (!reader.get(count) || count > thread_contexts().size()) return false;
    std::vector<GuestCounters> guests(count);
    for (auto& guest : guests) if (!reader.get(guest.thread) || !get_counters(reader, guest.counters)) return false;
    if (!reader.done()) return false;

    for (std::size_t index = 0; index < queue_lifetimes.size(); ++index) {
        queue_lifetimes[index].generation.store(lifetimes[index].second, std::memory_order_relaxed);
        queue_lifetimes[index].address.store(lifetimes[index].first, std::memory_order_release);
    }
    canonical_requests = canonical;
    for (std::size_t index = 0; index < native_roles.size(); ++index)
        native_counters[static_cast<std::size_t>(native_roles[index])] = natives[index];
    thread_generations.fill({});
    std::copy(generations.begin(), generations.end(), thread_generations.begin());
    std::size_t applied = 0;
    for (auto* context : thread_contexts()) {
        if (!context) continue;
        for (const auto& guest : guests) if (guest.thread == context->park.thread) {
            context->message_counters = guest.counters;
            ++applied;
        }
    }
    return applied == guests.size();
}

std::uint64_t ultramodern::next_message_thread_generation(std::int32_t id) {
    if (!tracking()) return 0;
    for (auto& entry : thread_generations) {
        if (entry.generation && entry.id == id) return ++entry.generation;
        if (!entry.generation) {
            entry.id = id;
            return entry.generation = 1;
        }
    }
    registry_overflow.store(true, std::memory_order_relaxed);
    if (ultramodern::frame_step::enabled()) ultramodern::frame_step::fail("frame-step thread generation registry exhausted");
    return 0;
}

struct QueuedMessage {
    PTR(OSMesgQueue) mq;
    OSMesg mesg;
    bool jam;
    bool requeue_if_blocked;
    ultramodern::MessageOrigin audit{};
};

static moodycamel::BlockingConcurrentQueue<QueuedMessage> external_messages {};
std::bitset<32> requeue_enabled;

namespace {
constexpr std::size_t step_capacity = 4096;
struct StepCell {
    std::atomic<std::uint64_t> turn{0};
    QueuedMessage message{};
};
struct StepIngress {
    std::array<StepCell, step_capacity> cells{};
    std::atomic<std::uint64_t> tail{0};
    std::uint64_t head = 0;
    void initialize() noexcept {
        for (std::size_t index = 0; index < step_capacity; ++index) cells[index].turn.store(index);
    }
    void push(const QueuedMessage& message) {
        auto position = tail.load(std::memory_order_relaxed);
        for (;;) {
            auto& cell = cells[position % step_capacity];
            const auto turn = cell.turn.load(std::memory_order_acquire);
            if (turn < position) ultramodern::frame_step::fail("frame-step ingress capacity exceeded");
            if (turn != position) { position = tail.load(std::memory_order_relaxed); continue; }
            if (tail.compare_exchange_weak(position, position + 1, std::memory_order_relaxed)) {
                cell.message = message;
                cell.turn.store(position + 1, std::memory_order_release);
                ultramodern::frame_step::wake();
                return;
            }
        }
    }
    bool pop(QueuedMessage& message) {
        auto& cell = cells[head % step_capacity];
        if (cell.turn.load(std::memory_order_acquire) != head + 1) return false;
        message = cell.message;
        cell.turn.store(head + step_capacity, std::memory_order_release);
        ++head;
        return true;
    }
    bool pending() const noexcept { return tail.load(std::memory_order_acquire) != head; }
} step_ingress;
}

void ultramodern::frame_step::initialize_ingress() noexcept {
    step_ingress.initialize();
}

void ultramodern::set_message_queue_control(const ultramodern::MessageQueueControl& mqc) {
    requeue_enabled.reset();
    requeue_enabled.set(static_cast<int>(EventMessageSource::Timer), mqc.requeue_timer);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Sp), mqc.requeue_sp);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Si), mqc.requeue_si);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Ai), mqc.requeue_ai);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Vi), mqc.requeue_vi);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Pi), mqc.requeue_pi);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Dp), mqc.requeue_dp);
}

static bool source_requeue(ultramodern::EventMessageSource source) {
    // Periodic VI/AI retain their configured nonblocking/coalescing policy.
    // A full periodic queue must not manufacture retry-driven clock progress.
    if (ultramodern::frame_step::enabled() &&
        source != ultramodern::EventMessageSource::Vi && source != ultramodern::EventMessageSource::Ai) return true;
    return requeue_enabled[static_cast<int>(source)];
}

static QueuedMessage make_message(PTR(OSMesgQueue) mq, OSMesg msg, bool jam,
                                  bool requeue, std::uint8_t source) {
    QueuedMessage message{mq, msg, jam, requeue};
    if (tracking()) {
        auto& audit = message.audit;
        audit.source = source;
        audit.producer = producer_identity;
        audit.request = producer_identity.role == ultramodern::MessageProducerRole::unknown
            ? 0 : ++own_counters().request;
        audit.correlation = correlation.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ultramodern::scheduler_observer_enabled() || ultramodern::frame_step::enabled()) {
            const auto task = ultramodern::scheduler_task();
            audit.task_id = task.id;
            audit.task_address = task.address;
            audit.task_type = task.type;
            audit.task_data = task.data;
            if (ultramodern::frame_step::enabled() && (source == static_cast<std::uint8_t>(ultramodern::EventMessageSource::Vi) ||
                source == static_cast<std::uint8_t>(ultramodern::EventMessageSource::Ai) ||
                source == static_cast<std::uint8_t>(ultramodern::EventMessageSource::Timer))) {
                // Canonical VI/AI/timer messages carry a fixed identity and their own counter (written by idle only).
                audit.producer = {source == static_cast<std::uint8_t>(ultramodern::EventMessageSource::Timer)
                    ? ultramodern::MessageProducerRole::timer : ultramodern::MessageProducerRole::vi, 0, 1};
                audit.request = ++canonical_requests[source];
            }
        }
        audit.enqueued_generation = queue_generation(static_cast<std::uint32_t>(mq));
    }
    return message;
}

static void enqueue_message(QueuedMessage message) {
    const auto publish = [&] {
        if (ultramodern::frame_step::enabled()) step_ingress.push(message);
        else external_messages.enqueue(message);
    };
    if (!ultramodern::scheduler_observer_enabled()) {
        publish();
        return;
    }
    ultramodern::SchedulerEvent event{ultramodern::SchedulerEventKind::enqueue_begin};
    event.origin = message.audit;
    event.queue = static_cast<std::uint32_t>(message.mq);
    event.queue_generation = message.audit.enqueued_generation;
    event.message = static_cast<std::uint32_t>(message.mesg);
    event.jam = message.jam;
    event.requeue = message.requeue_if_blocked;
    ultramodern::emit_scheduler_event(event);
    publish();
    event.kind = ultramodern::SchedulerEventKind::enqueue_end;
    ultramodern::emit_scheduler_event(event);
}

std::uint64_t ultramodern::frame_step::queue_generation(std::uint32_t address) {
    return ::queue_generation(address);
}

void ultramodern::frame_step::enqueue_registered(PTR(OSMesgQueue) queue, OSMesg message, int source,
                                                std::uint64_t registration, std::uint64_t queue_lifetime) {
    auto value = make_message(queue, message, false, source_requeue(static_cast<EventMessageSource>(source)),
        static_cast<std::uint8_t>(source));
    value.audit.registration_generation = registration;
    value.audit.enqueued_generation = queue_lifetime;
    enqueue_message(value);
}

void ultramodern::enqueue_external_message_src(PTR(OSMesgQueue) mq, OSMesg msg, bool jam, EventMessageSource src) {
    enqueue_message(make_message(mq, msg, jam, source_requeue(src), static_cast<std::uint8_t>(src)));
}

void ultramodern::enqueue_external_message(PTR(OSMesgQueue) mq, OSMesg msg, bool jam, bool requeue_if_blocked) {
    enqueue_message(make_message(mq, msg, jam, requeue_if_blocked, 255));
}

bool do_send(RDRAM_ARG PTR(OSMesgQueue) mq_, OSMesg msg, bool jam, bool block,
             const ultramodern::MessageOrigin* origin = nullptr, bool requeue = false);

static void observe_delivery(RDRAM_ARG QueuedMessage& message, bool sent,
                              ultramodern::MessageDeliveryContext context, std::uint64_t drain) {
    if (!observer) { if (tracking()) ++message.audit.attempt; return; }
    ultramodern::MessageDelivery audit{message.audit};
    audit.queue = static_cast<std::uint32_t>(message.mq);
    audit.message = static_cast<std::uint32_t>(message.mesg);
    audit.jam = message.jam;
    audit.requeue = message.requeue_if_blocked;
    audit.queue_generation = queue_generation(audit.queue);
    audit.outcome = sent ? ultramodern::MessageDeliveryOutcome::deliver :
        (message.requeue_if_blocked ? ultramodern::MessageDeliveryOutcome::requeue :
                                     ultramodern::MessageDeliveryOutcome::drop);
    audit.context = context;
    audit.consumer = producer_identity;
    audit.os_call = own_counters().active_os_call;
    audit.drain = drain;
    audit.registry_overflow = registry_overflow.load(std::memory_order_relaxed);
    observer(observer_context, rdram, audit);
    ++message.audit.attempt;
}

namespace { bool step_messages_pending = false; }
bool ultramodern::frame_step::ingress_pending() noexcept {
    return step_messages_pending || step_ingress.pending();
}
bool ultramodern::frame_step::drain_ingress(RDRAM_ARG1) {
    // Only idle consumes this ring. Native completions have all retired before
    // this batch is sealed, so host publication timing cannot select a drainer.
    static std::array<QueuedMessage, step_capacity> pending{};
    static std::size_t count = 0;
    while (count < pending.size() && step_ingress.pop(pending[count])) ++count;
    if (count == pending.size()) {
        QueuedMessage excess;
        if (step_ingress.pop(excess)) fail("frame-step pending ingress capacity exceeded");
    }
    std::sort(pending.begin(), pending.begin() + count, [](const auto& a, const auto& b) {
        const auto key = [](const auto& message) {
            const auto& origin = message.audit;
            return std::tuple{origin.task_id, origin.source, origin.producer.role,
                origin.producer.thread, origin.producer.generation, origin.request};
        };
        return key(a) < key(b);
    });
    DrainScope drain;
    std::size_t remaining = 0;
    for (std::size_t index = 0; index < count; ++index) {
        auto& message = pending[index];
        ++drain.count;
        if (message.audit.enqueued_generation && message.audit.enqueued_generation != ::queue_generation(static_cast<std::uint32_t>(message.mq)))
            fail("frame-step completion queue lifetime changed before delivery");
        const bool sent = do_send(PASS_RDRAM message.mq, message.mesg, message.jam, false,
                                  &message.audit, message.requeue_if_blocked);
        observe_delivery(PASS_RDRAM message, sent, MessageDeliveryContext::wait, drain.ordinal);
        if (!sent && message.requeue_if_blocked) pending[remaining++] = message;
    }
    count = remaining;
    step_messages_pending = count != 0;
    return !thread_queue_empty(PASS_RDRAM running_queue);
}

void dequeue_external_messages(RDRAM_ARG1) {
    if (ultramodern::frame_step::enabled()) return;
    DrainScope drain;
    QueuedMessage to_send;
    std::vector<QueuedMessage> requeued_messages{};
    while (external_messages.try_dequeue(to_send)) {
        ++drain.count;
        const bool sent = do_send(PASS_RDRAM to_send.mq, to_send.mesg, to_send.jam, false, &to_send.audit, to_send.requeue_if_blocked);
        observe_delivery(PASS_RDRAM to_send, sent, active_drain_context, drain.ordinal);
        if (!sent && to_send.requeue_if_blocked) requeued_messages.push_back(to_send);
    }
    for (QueuedMessage& cur_mesg : requeued_messages) external_messages.enqueue(cur_mesg);
}

void ultramodern::wait_for_external_message(RDRAM_ARG1) {
    if (frame_step::enabled()) {
        frame_step::idle(PASS_RDRAM1);
        return;
    }
    DrainScope drain;
    QueuedMessage to_send;
    external_messages.wait_dequeue(to_send);
    ++drain.count;
    const bool sent = do_send(PASS_RDRAM to_send.mq, to_send.mesg, to_send.jam, false, &to_send.audit, to_send.requeue_if_blocked);
    observe_delivery(PASS_RDRAM to_send, sent, MessageDeliveryContext::wait, drain.ordinal);
    if (!sent && to_send.requeue_if_blocked) external_messages.enqueue(to_send);
}

void ultramodern::wait_for_external_message_timed(RDRAM_ARG u32 millis) {
    if (frame_step::enabled()) {
        frame_step::idle(PASS_RDRAM1);
        return;
    }
    DrainScope drain;
    QueuedMessage to_send;
    if (external_messages.wait_dequeue_timed(to_send, std::chrono::milliseconds{millis})) {
        ++drain.count;
        const bool sent = do_send(PASS_RDRAM to_send.mq, to_send.mesg, to_send.jam, false, &to_send.audit, to_send.requeue_if_blocked);
        observe_delivery(PASS_RDRAM to_send, sent, MessageDeliveryContext::timed_wait, drain.ordinal);
        if (!sent && to_send.requeue_if_blocked) external_messages.enqueue(to_send);
    }
}

extern "C" void osCreateMesgQueue(RDRAM_ARG PTR(OSMesgQueue) mq_, PTR(OSMesg) msg, s32 count) {
    queue_generation(static_cast<std::uint32_t>(mq_), true);
    OSMesgQueue *mq = TO_PTR(OSMesgQueue, mq_);
    mq->blocked_on_recv = NULLPTR;
    mq->blocked_on_send = NULLPTR;
    mq->msgCount = count;
    mq->msg = msg;
    mq->validCount = 0;
    mq->first = 0;
}

s32 MQ_GET_COUNT(OSMesgQueue *mq) {
    return mq->validCount;
}

s32 MQ_IS_EMPTY(OSMesgQueue *mq) {
    return mq->validCount == 0;
}

s32 MQ_IS_FULL(OSMesgQueue* mq) {
    return MQ_GET_COUNT(mq) >= mq->msgCount;
}

bool do_send(RDRAM_ARG PTR(OSMesgQueue) mq_, OSMesg msg, bool jam, bool block,
             const ultramodern::MessageOrigin* origin, bool requeue) {
    OSMesgQueue* mq = TO_PTR(OSMesgQueue, mq_);
    if (!block) {
        // If non-blocking, fail if the queue is full.
        if (MQ_IS_FULL(mq)) {
            if (ultramodern::scheduler_observer_enabled())
                observe_queue(ultramodern::SchedulerEventKind::queue_send_fail, mq_, mq, msg, mq->validCount, jam, origin, requeue);
            return false;
        }
    }
    else {
        // Otherwise, yield this thread until the queue has room.
        while (MQ_IS_FULL(mq)) {
            debug_printf("[Message Queue] Thread %d is blocked on send\n", TO_PTR(OSThread, ultramodern::this_thread())->id);
            const bool restored = ultramodern::frame_step::take_restored_park(true);
            if (ultramodern::scheduler_observer_enabled() && !restored)
                observe_queue(ultramodern::SchedulerEventKind::block_send, mq_, mq, msg, mq->validCount, jam, origin, requeue);
            if (!restored) ultramodern::thread_queue_insert(PASS_RDRAM GET_MEMBER(OSMesgQueue, mq_, blocked_on_send), ultramodern::this_thread());
            ultramodern::frame_step::site_audit_park(PASS_RDRAM jam ? ultramodern::frame_step::ParkKind::jam :
                ultramodern::frame_step::ParkKind::send, mq_, msg);
            if (restored) ultramodern::frame_step::restored_park_ack(PASS_RDRAM1);
            else ultramodern::run_next_thread_and_wait(PASS_RDRAM1);
            ultramodern::frame_step::site_audit_unpark(PASS_RDRAM1);
        }
    }
    const auto before = ultramodern::scheduler_observer_enabled() ? mq->validCount : 0;
    
    if (jam) {
        // Jams insert at the head of the message queue's buffer.
        mq->first = (mq->first + mq->msgCount - 1) % mq->msgCount;
        TO_PTR(OSMesg, mq->msg)[mq->first] = msg;
        mq->validCount++;
    }
    else {
        // Sends insert at the tail of the message queue's buffer.
        s32 last = (mq->first + mq->validCount) % mq->msgCount;
        TO_PTR(OSMesg, mq->msg)[last] = msg;
        mq->validCount++;
    }

    // If any threads were blocked on receiving from this message queue, pop the first one and schedule it.
    PTR(PTR(OSThread)) blocked_queue = GET_MEMBER(OSMesgQueue, mq_, blocked_on_recv);
    PTR(OSThread) awakened = NULLPTR;
    if (!ultramodern::thread_queue_empty(PASS_RDRAM blocked_queue)) {
        awakened = ultramodern::thread_queue_pop(PASS_RDRAM blocked_queue);
    }
    if (ultramodern::scheduler_observer_enabled())
        observe_queue(ultramodern::SchedulerEventKind::queue_send, mq_, mq, msg, before, jam, origin, requeue,
            awakened ? thread_identity(TO_PTR(OSThread, awakened)) : ultramodern::MessageProducerIdentity{});
    if (awakened) ultramodern::schedule_running_thread(PASS_RDRAM awakened);
    
    return true;
}

bool do_recv(RDRAM_ARG PTR(OSMesgQueue) mq_, PTR(OSMesg) msg_, bool block) {
    OSMesgQueue* mq = TO_PTR(OSMesgQueue, mq_);
    if (!block) {
        // If non-blocking, fail if the queue is empty
        if (MQ_IS_EMPTY(mq)) {
            if (ultramodern::scheduler_observer_enabled())
                observe_queue(ultramodern::SchedulerEventKind::queue_receive_fail, mq_, mq, 0, mq->validCount);
            ultramodern::frame_step::poll_receive(PASS_RDRAM1);
            return false;
        }
    } else {
        // Otherwise, yield this thread in a loop until the queue is no longer full
        while (MQ_IS_EMPTY(mq)) {
            debug_printf("[Message Queue] Thread %d is blocked on receive\n", TO_PTR(OSThread, ultramodern::this_thread())->id);
            const bool restored = ultramodern::frame_step::take_restored_park(true);
            if (ultramodern::scheduler_observer_enabled() && !restored)
                observe_queue(ultramodern::SchedulerEventKind::block_recv, mq_, mq, 0, mq->validCount);
            if (!restored) ultramodern::thread_queue_insert(PASS_RDRAM GET_MEMBER(OSMesgQueue, mq_, blocked_on_recv), ultramodern::this_thread());
            ultramodern::frame_step::site_audit_park(PASS_RDRAM ultramodern::frame_step::ParkKind::recv, mq_, msg_);
            if (restored) ultramodern::frame_step::restored_park_ack(PASS_RDRAM1);
            else ultramodern::run_next_thread_and_wait(PASS_RDRAM1);
            ultramodern::frame_step::site_audit_unpark(PASS_RDRAM1);
        }
    }

    const auto before = ultramodern::scheduler_observer_enabled() ? mq->validCount : 0;
    const auto popped = (msg_ != NULLPTR || ultramodern::scheduler_observer_enabled())
        ? TO_PTR(OSMesg, mq->msg)[mq->first] : OSMesg{};
    if (msg_ != NULLPTR) {
        *TO_PTR(OSMesg, msg_) = popped;
    }
    
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;

    // If any threads were blocked on sending to this message queue, pop the first one and schedule it.
    PTR(PTR(OSThread)) blocked_queue = GET_MEMBER(OSMesgQueue, mq_, blocked_on_send);
    PTR(OSThread) awakened = NULLPTR;
    if (!ultramodern::thread_queue_empty(PASS_RDRAM blocked_queue)) {
        awakened = ultramodern::thread_queue_pop(PASS_RDRAM blocked_queue);
    }
    if (ultramodern::scheduler_observer_enabled())
        observe_queue(ultramodern::SchedulerEventKind::queue_receive, mq_, mq, popped, before, false, nullptr, false,
            awakened ? thread_identity(TO_PTR(OSThread, awakened)) : ultramodern::MessageProducerIdentity{});
    if (awakened) ultramodern::schedule_running_thread(PASS_RDRAM awakened);

    return true;
}

extern "C" s32 osSendMesg(RDRAM_ARG PTR(OSMesgQueue) mq_, OSMesg msg, s32 flags) {
    OSMesgQueue *mq = TO_PTR(OSMesgQueue, mq_);
    bool jam = false;
    
    // Don't directly send to the message queue if this isn't a game thread to avoid contention.
    if (!ultramodern::is_game_thread()) {
        ultramodern::enqueue_external_message(mq_, msg, jam, false);
        return 0;
    }
    
    OsCall call{ultramodern::MessageDeliveryContext::drain_send, static_cast<std::uint32_t>(mq_)};
    std::optional<QueuedMessage> audit_message;
    if (tracking()) audit_message.emplace(make_message(mq_, msg, jam, false, 255));
    // Handle any messages that have been received from an external thread.
    dequeue_external_messages(PASS_RDRAM1);

    // Try to send the message.
    bool sent = do_send(PASS_RDRAM mq_, msg, jam, flags == OS_MESG_BLOCK, audit_message ? &audit_message->audit : nullptr);
    if (audit_message)
        observe_delivery(PASS_RDRAM *audit_message, sent, ultramodern::MessageDeliveryContext::send,
                         ++drain_ordinal);
    
    // Check the queue to see if this thread should swap execution to another.
    ultramodern::check_running_queue(PASS_RDRAM1);

    return sent ? 0 : -1;
}

extern "C" s32 osJamMesg(RDRAM_ARG PTR(OSMesgQueue) mq_, OSMesg msg, s32 flags) {
    OSMesgQueue *mq = TO_PTR(OSMesgQueue, mq_);
    bool jam = true;
    
    // Don't directly send to the message queue if this isn't a game thread to avoid contention.
    if (!ultramodern::is_game_thread()) {
        ultramodern::enqueue_external_message(mq_, msg, jam, false);
        return 0;
    }
    
    OsCall call{ultramodern::MessageDeliveryContext::drain_jam, static_cast<std::uint32_t>(mq_)};
    std::optional<QueuedMessage> audit_message;
    if (tracking()) audit_message.emplace(make_message(mq_, msg, jam, false, 255));
    // Handle any messages that have been received from an external thread.
    dequeue_external_messages(PASS_RDRAM1);

    // Try to send the message.
    bool sent = do_send(PASS_RDRAM mq_, msg, jam, flags == OS_MESG_BLOCK, audit_message ? &audit_message->audit : nullptr);
    if (audit_message)
        observe_delivery(PASS_RDRAM *audit_message, sent, ultramodern::MessageDeliveryContext::jam,
                         ++drain_ordinal);
    
    // Check the queue to see if this thread should swap execution to another.
    ultramodern::check_running_queue(PASS_RDRAM1);

    return sent ? 0 : -1;
}

extern "C" s32 osRecvMesg(RDRAM_ARG PTR(OSMesgQueue) mq_, PTR(OSMesg) msg_, s32 flags) {
    OSMesgQueue *mq = TO_PTR(OSMesgQueue, mq_);
    
    assert(ultramodern::is_game_thread() && "RecvMesg not allowed outside of game threads.");
    OsCall call{ultramodern::MessageDeliveryContext::drain_recv, static_cast<std::uint32_t>(mq_)};
    
    // Handle any messages that have been received from an external thread.
    dequeue_external_messages(PASS_RDRAM1);

    // Try to receive a message.
    bool received = do_recv(PASS_RDRAM mq_, msg_, flags == OS_MESG_BLOCK);
    
    // Check the queue to see if this thread should swap execution to another.
    ultramodern::check_running_queue(PASS_RDRAM1);

    return received ? 0 : -1;
}
