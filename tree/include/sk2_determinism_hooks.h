#ifndef SK2_DETERMINISM_HOOKS_H
#define SK2_DETERMINISM_HOOKS_H

#include "recomp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* us.toml instruction hooks observe the pinned USA functions. They do not
 * modify ctx or guest RAM. IDs 100/101 bracket the leaf allocator call. */
void sk2_determinism_hook(uint8_t* rdram, recomp_context* ctx,
                          unsigned kind, unsigned subject, unsigned value);
void recomp_determinism_bind(uint8_t* rdram, recomp_context* ctx);
void recomp_determinism_task_state(uint8_t* rdram, recomp_context* ctx);
void recomp_determinism_cache_release(uint8_t* rdram, recomp_context* ctx);

#ifdef __cplusplus
}
#endif

#endif
