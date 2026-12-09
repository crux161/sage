/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Portable C99 work-stealing / dynamic-chunk job pool for SAGE.
 * Uses POSIX pthreads when SAGE_ENABLE_PTHREADS is defined (macOS, Linux,
 * KUMO/relibc) and degrades cleanly to inline single-thread execution when
 * worker_count is 0 or threading is disabled at compile time.
 */
#ifndef SAGE_JOBS_H
#define SAGE_JOBS_H

#include <stdint.h>
#include "sage_ecs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SageJobPool SageJobPool;

typedef struct SageJobPoolConfig {
    /*
     * Number of background worker threads to spawn. The calling thread also
     * participates as thread_index 0 during sage_jobs_parallel_for(), so N
     * workers yield up to N + 1 concurrent execution lanes. Pass 0 for purely
     * synchronous inline execution.
     */
    uint32_t worker_count;
} SageJobPoolConfig;

/*
 * Processes the half-open index range [begin_index, end_index).
 * thread_index is 0 for the calling thread and 1..worker_count for workers.
 */
typedef void (*SageParallelForFn)(uint32_t begin_index,
                                  uint32_t end_index,
                                  uint32_t thread_index,
                                  void* user_data);

/*
 * Returns a sensible background worker count for the host (typically
 * hardware_threads - 1, clamped to [1, 15], or 0 when compiled without threads).
 */
uint32_t sage_jobs_recommended_workers(void);

SageJobPool* sage_jobs_create(const SageJobPoolConfig* config);
void sage_jobs_destroy(SageJobPool* pool);

/* Actual number of background workers running in the pool (0 if inline). */
uint32_t sage_jobs_worker_count(const SageJobPool* pool);

/*
 * Splits [0, item_count) into dynamic chunks of grain_size (0 selects 1) and
 * dispatches them across workers plus the calling thread, blocking until all
 * chunks complete. Dynamic chunk claiming keeps heterogeneous big.LITTLE cores
 * (e.g. RK3588 4xA76 + 4xA55) balanced without tail stalls.
 */
SageResult sage_jobs_parallel_for(SageJobPool* pool,
                                  uint32_t item_count,
                                  uint32_t grain_size,
                                  SageParallelForFn function,
                                  void* user_data);

/* Submit one background task (function receives [0,1), worker index >= 1).
 * A zero-worker pool executes inline. Only one batch may own a pool at once;
 * BUSY leaves the output token and task untouched. Keep user_data alive until
 * poll/wait returns OK. Poll/wait releases ownership; do not destroy a pool
 * before waiting for its outstanding task. No allocations after pool creation.
 * A token remains queryable until a later async submission completes. */
SageResult sage_jobs_dispatch(SageJobPool* pool, SageParallelForFn function,
                              void* user_data, uint64_t* out_token);
SageResult sage_jobs_poll(SageJobPool* pool, uint64_t token);
SageResult sage_jobs_wait(SageJobPool* pool, uint64_t token);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_JOBS_H */
