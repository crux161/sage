/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Portable C99 job pool and task scheduler for SAGE.
 * Uses POSIX pthreads when SAGE_ENABLE_PTHREADS is defined (macOS, Linux,
 * KUMO/relibc) and degrades cleanly to inline single-thread execution when
 * worker_count is 0 or threading is disabled at compile time.
 *
 * M32: the pool is a shared scheduler rather than a single-batch resource.
 * Any number of threads may run parallel_for batches and submit tasks at once;
 * tasks carry dependencies, priorities and cooperative cancellation, and live
 * in a bounded preallocated table so a full queue returns an error (back-
 * pressure) instead of growing or blocking. A zero-worker pool runs everything
 * on the submitting thread in a fixed order: the deterministic mode.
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
 * (e.g. RK3588 4xA76 + 4xA55) balanced without tail stalls. Several threads,
 * including tasks running on the pool, may run batches at the same time;
 * workers serve batches before queued tasks.
 */
SageResult sage_jobs_parallel_for(SageJobPool* pool,
                                  uint32_t item_count,
                                  uint32_t grain_size,
                                  SageParallelForFn function,
                                  void* user_data);

/* =========================================================================
 * M32 task scheduler
 * =========================================================================*/
#define SAGE_JOBS_ABI_VERSION 2u

typedef struct SageJobPoolConfigEx {
    uint32_t struct_size;       /* sizeof(SageJobPoolConfigEx) */
    uint32_t worker_count;      /* As SageJobPoolConfig.worker_count */
    uint32_t max_tasks;         /* Live task slots; 0 selects 1024 */
    uint32_t max_dependencies;  /* Live dependency edges; 0 selects 4 * max_tasks */
    /* Most BACKGROUND tasks running at once, so long I/O or decompression
     * cannot occupy every worker. 0 selects max(1, workers - 1). */
    uint32_t background_lanes;
    uint32_t reserved;
    const struct SageAllocator* allocator; /* NULL selects the default heap */
} SageJobPoolConfigEx;

SageJobPoolConfigEx sage_jobs_config_default(void);
/* All task storage is allocated here; submission never allocates. */
SageJobPool* sage_jobs_create_ex(const SageJobPoolConfigEx* config);

/* 0 is never a valid handle. The high 32 bits are a slot generation. */
typedef uint64_t SageTaskHandle;
#define SAGE_TASK_NULL ((SageTaskHandle)0)

/* Ready tasks run highest priority first, FIFO within a priority. Work never
 * pre-empts a running task; a steady supply of higher-priority work can
 * starve lower priorities. */
typedef enum SageTaskPriority {
    SAGE_TASK_PRIORITY_HIGH = 0,
    SAGE_TASK_PRIORITY_NORMAL = 1,
    SAGE_TASK_PRIORITY_LOW = 2,
    SAGE_TASK_PRIORITY_BACKGROUND = 3, /* Limited to background_lanes */
    SAGE_TASK_PRIORITY_COUNT = 4
} SageTaskPriority;

enum {
    /* Not runnable until sage_jobs_task_release_hold(). */
    SAGE_TASK_HELD = 1u << 0,
    /* Runs only inside sage_jobs_pump_main() on the thread that pumps it. */
    SAGE_TASK_MAIN_THREAD = 1u << 1,
    /* Runs even if a dependency failed or was cancelled (cleanup work). */
    SAGE_TASK_ALWAYS_RUN = 1u << 2,
    /* No handle is returned; the slot is recycled on completion. */
    SAGE_TASK_DETACHED = 1u << 3
};

typedef struct SageTaskContext {
    SageJobPool* pool;
    SageTaskHandle handle;
    uint32_t thread_index; /* 0 = a non-worker thread, 1..workers = worker */
    uint32_t priority;
} SageTaskContext;

/* The return value becomes the task result. Return SAGE_ERR_CANCELLED after
 * observing sage_jobs_task_cancelled() to report a cooperative stop. */
typedef SageResult (*SageTaskFn)(const SageTaskContext* context, void* user_data);

typedef struct SageTaskDesc {
    uint32_t struct_size;   /* sizeof(SageTaskDesc) */
    uint32_t priority;      /* SageTaskPriority */
    uint32_t flags;         /* SAGE_TASK_* */
    uint32_t dependency_count;
    const SageTaskHandle* dependencies;
    SageTaskFn function;
    void* user_data;
    const char* name;       /* Trace label; must outlive the task */
} SageTaskDesc;

/*
 * Submits a task that becomes ready when every dependency has completed.
 * A dependency that failed or was cancelled cancels this task (result
 * SAGE_ERR_CANCELLED) unless SAGE_TASK_ALWAYS_RUN is set. A dependency handle
 * that was already released counts as completed successfully.
 *
 * Returns SAGE_ERR_LIMIT, without side effects, when no task slot or
 * dependency edge is free. On a zero-worker pool a ready task runs before
 * this call returns, as do dependents it releases, in submission order.
 * out_handle may be NULL only with SAGE_TASK_DETACHED.
 */
SageResult sage_jobs_submit(SageJobPool* pool, const SageTaskDesc* desc,
                            SageTaskHandle* out_handle);

/*
 * Requests cancellation. A queued or held task completes as
 * SAGE_ERR_CANCELLED without running; a task waiting on dependencies does so
 * when they finish. A running task only sees sage_jobs_task_cancelled().
 */
SageResult sage_jobs_task_cancel(SageJobPool* pool, SageTaskHandle handle);
SageResult sage_jobs_task_release_hold(SageJobPool* pool, SageTaskHandle handle);
int sage_jobs_task_cancelled(const SageTaskContext* context);

/*
 * Poll returns SAGE_ERR_BUSY while the task is unfinished. Once it has
 * finished, poll and wait return SAGE_OK, store the task's own result in
 * *out_result (optional) and release the handle; a released or unknown handle
 * returns SAGE_ERR_NOT_FOUND.
 *
 * wait runs the task itself on the calling thread if it is still queued, and
 * otherwise runs other ready tasks while it waits (up to 32 nested waits per
 * thread), so tasks may wait on each other without exhausting the workers.
 * It never runs MAIN_THREAD tasks. thread_index 0 is shared by every
 * non-worker thread, so per-lane scratch is only exclusive within one
 * parallel_for batch. On a zero-worker pool, waiting on a task that needs a
 * hold release or main-thread pump returns SAGE_ERR_BUSY instead of blocking.
 */
SageResult sage_jobs_task_poll(SageJobPool* pool, SageTaskHandle handle,
                               SageResult* out_result);
SageResult sage_jobs_task_wait(SageJobPool* pool, SageTaskHandle handle,
                               SageResult* out_result);
/* Gives up the handle; the slot is recycled once the task completes. */
SageResult sage_jobs_task_release(SageJobPool* pool, SageTaskHandle handle);

/*
 * Runs queued MAIN_THREAD tasks in FIFO order until the queue is empty,
 * max_tasks have run (0 = no count limit) or budget_ns has elapsed (0 = no
 * time limit; checked after each task, so one task always runs if queued).
 */
SageResult sage_jobs_pump_main(SageJobPool* pool, uint64_t budget_ns,
                               uint32_t max_tasks, uint32_t* out_ran);

enum {
    /* Cancel every unfinished task first (running tasks still finish). */
    SAGE_JOBS_QUIESCE_CANCEL = 1u << 0
};
/*
 * Returns once no task is queued, held, waiting or running. Without CANCEL it
 * helps run ready and MAIN_THREAD tasks, so call it from the thread that
 * pumps main work. A zero-worker pool with a task still held returns
 * SAGE_ERR_BUSY. sage_jobs_destroy() quiesces with CANCEL; handles are then
 * invalid.
 */
SageResult sage_jobs_quiesce(SageJobPool* pool, uint32_t flags);

typedef struct SageJobStats {
    uint32_t struct_size;
    uint32_t worker_count;
    uint32_t max_tasks;
    uint32_t max_dependencies;
    uint32_t live_tasks;       /* Slots not yet recycled */
    uint32_t ready_tasks;      /* Queued for workers */
    uint32_t main_tasks;       /* Queued for sage_jobs_pump_main */
    uint32_t running_tasks;
    uint32_t peak_live_tasks;
    uint32_t peak_dependencies;
    uint64_t submitted;
    uint64_t completed;        /* Ran and returned SAGE_OK */
    uint64_t failed;           /* Ran and returned an error */
    uint64_t cancelled;        /* Finished as SAGE_ERR_CANCELLED without running */
    uint64_t rejected;         /* Submissions refused with SAGE_ERR_LIMIT */
    uint64_t parallel_for_batches;
    uint64_t parallel_for_chunks;
} SageJobStats;
SageResult sage_jobs_get_stats(const SageJobPool* pool, SageJobStats* out_stats);

/*
 * Legacy single-task API, now a thin wrapper over the scheduler: any number
 * of dispatches may be outstanding. dispatch returns SAGE_ERR_BUSY when the
 * task table is full and leaves *out_token untouched. A zero-worker pool runs
 * the task inline. poll/wait return SAGE_OK once and release the token; a
 * released token returns SAGE_ERR_NOT_FOUND. Keep user_data alive until
 * poll/wait returns OK.
 */
SageResult sage_jobs_dispatch(SageJobPool* pool, SageParallelForFn function,
                              void* user_data, uint64_t* out_token);
SageResult sage_jobs_poll(SageJobPool* pool, uint64_t token);
SageResult sage_jobs_wait(SageJobPool* pool, uint64_t token);

/*
 * Lets sage_ecs_advance() run systems with declared access concurrently on
 * this pool (see SageSystemDesc). NULL pool restores serial execution. The
 * pool must outlive the binding.
 */
SageResult sage_jobs_bind_world(SageJobPool* pool, SageWorld* world);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_JOBS_H */
