#ifndef SK2_DETERMINISM_EVENTS_SCHEMA_H
#define SK2_DETERMINISM_EVENTS_SCHEMA_H

/* Diagnostic context only: these words never participate in simulation hashes.
 * Guest addresses identify resources within one run; allocator/task slots can
 * be reused after release/cleanup. All signed scalars retain their u32 bits. */
#define SK2_DET_EVENT_KINDS(X) \
    X(cache_hit, 1) \
    X(cache_miss, 2) \
    X(cache_release, 3) \
    X(cache_evict, 4) \
    X(dma_unlock, 5) \
    X(task_create, 6) \
    X(task_state, 7) \
    X(task_callback, 8) \
    X(task_dispatch, 9) \
    X(task_cleanup, 10) \
    X(cache_snapshot, 11)

#define SK2_DET_EVENT_FIELDS(X) \
    X(global_tick) \
    X(frame) \
    X(completed_frame) \
    X(rng_a) \
    X(rng_b) \
    X(scheduler) \
    X(scheduler_state) \
    X(task) \
    X(callback) \
    X(asset) \
    X(buffer) \
    X(refs) \
    X(locked) \
    X(dma_sequence) \
    X(cleanup_frame) \
    X(old_state) \
    X(new_state) \
    X(old_callback) \
    X(new_callback)

/* Bind guest globals on the first renderFrame capture. Earlier assets are
 * emitted as cache_snapshot records, not fabricated cache-hit events. */
#define SK2_DET_EVENT_CONTEXT_FIELDS(X) \
    X(global_tick) \
    X(frame) \
    X(completed_frame) \
    X(rng_a) \
    X(rng_b) \
    X(scheduler) \
    X(task) \
    X(allocator_head)

#define SK2_DET_EVENT_ENUM(name, value) SK2_DET_EVENT_##name = value,
enum { SK2_DET_EVENT_KINDS(SK2_DET_EVENT_ENUM) };
#undef SK2_DET_EVENT_ENUM
#define SK2_DET_EVENT_COUNT(name) + 1
enum { SK2_DET_EVENT_CONTEXT_WORDS = 0 SK2_DET_EVENT_CONTEXT_FIELDS(SK2_DET_EVENT_COUNT) };
#undef SK2_DET_EVENT_COUNT

#endif
