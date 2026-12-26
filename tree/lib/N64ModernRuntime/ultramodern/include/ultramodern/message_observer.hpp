#pragma once

#include <cstdint>

namespace ultramodern {
enum class MessageProducerRole : std::uint8_t { unknown, vi, sp_task, gfx, timer, guest };
enum class MessageDeliveryOutcome : std::uint8_t { deliver, requeue, drop };
enum class MessageDeliveryContext : std::uint8_t {
    drain, wait, timed_wait, send, jam, drain_send, drain_jam, drain_recv
};
struct MessageProducerIdentity {
    MessageProducerRole role = MessageProducerRole::unknown;
    std::int32_t thread = 0;
    std::uint64_t generation = 0;
};
struct MessageOrigin {
    std::uint8_t source = 255;
    MessageProducerIdentity producer{};
    std::uint64_t request = 0, correlation = 0;
    std::uint32_t attempt = 0;
    std::uint64_t enqueued_generation = 0;
    std::uint64_t registration_generation = 0;
    // Timeline-only metadata copied by the submitting guest, never native RAM reads.
    std::uint64_t task_id = 0;
    std::uint32_t task_address = 0, task_type = 0, task_data = 0;
};
struct MessageDelivery : MessageOrigin {
    std::uint32_t queue = 0;
    std::uint64_t queue_generation = 0;
    std::uint32_t message = 0;
    bool jam = false, requeue = false;
    MessageDeliveryOutcome outcome = MessageDeliveryOutcome::deliver;
    MessageDeliveryContext context = MessageDeliveryContext::drain;
    MessageProducerIdentity consumer{};
    std::uint64_t os_call = 0, drain = 0;
    bool registry_overflow = false;
};
using MessageDeliveryObserver = void (*)(void* context, std::uint8_t* rdram, const MessageDelivery&) noexcept;
// Install before runtime/guest thread creation; clear only after their joins.
// Observer runs only at serialized guest delivery sites, never native ingress.
void set_message_delivery_observer(MessageDeliveryObserver observer, void* context) noexcept;
// Per-producer message numbering state. One lives in every guest UltraThreadContext and one per native producer role
// (vi, sp_task, gfx, timer); a producer thread numbers its messages and OS calls only through the instance it is bound
// to, so the checkpoint `message_queues` domain can save and rewind all of them (see mesgqueue.cpp).
struct MessageCounters {
    std::uint64_t request = 0;        // request number of the producer's latest message
    std::uint64_t os_ordinal = 0;     // OS message calls made by this guest
    std::uint64_t active_os_call = 0; // ordinal of the call in progress, 0 outside one
};
// Binds the calling thread to `counters` and zeroes them. Without `counters`, a native producer role binds to that
// role's shared instance (one thread per role) and any other identity to a thread-local one that checkpoints never see.
void set_message_producer_identity(MessageProducerIdentity identity, MessageCounters* counters = nullptr) noexcept;
std::uint64_t next_message_thread_generation(std::int32_t id);
bool message_observer_overflowed() noexcept;
} // namespace ultramodern
