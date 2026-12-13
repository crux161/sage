/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_TRACE_H
#define SAGE_TRACE_H
/* M31 bounded, correlated diagnostic capture. C99; no OS/vendor types escape.
 * Control bindings change only while their subsystem is idle. The collector
 * must outlive every binding. Timed providers need a monotonic nanosecond clock
 * in the same domain; GPU duration samples carry a CPU observation anchor and
 * unknown uncertainty. No clock calibration or production networking is implied
 * by event categories.
 */
#include "sage_ecs.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_TRACE_ABI_VERSION 1u
#define SAGE_TRACE_AUTO_THREAD UINT32_MAX
#define SAGE_TRACE_MAX_LANES 128u
#define SAGE_TRACE_NAME_CAPACITY 128u
typedef enum SageTraceCategory {
    SAGE_TRACE_CPU = 0,
    SAGE_TRACE_GPU,
    SAGE_TRACE_JOB,
    SAGE_TRACE_IO,
    SAGE_TRACE_ASSET,
    SAGE_TRACE_NETWORK,
    SAGE_TRACE_ALLOCATION,
    SAGE_TRACE_SHADER,
    SAGE_TRACE_FAULT,
    SAGE_TRACE_CATEGORY_COUNT
} SageTraceCategory;
typedef enum SageTraceKind {
    SAGE_TRACE_SPAN = 0,
    SAGE_TRACE_COUNTER = 1,
    SAGE_TRACE_INSTANT = 2
} SageTraceKind;
typedef enum SageTraceClockSource {
    SAGE_TRACE_CPU_CLOCK = 0,
    SAGE_TRACE_GPU_CPU_ANCHOR = 1
} SageTraceClockSource;
typedef struct SageTraceEvent {
    uint64_t timestamp_ns, duration_ns, frame, correlation_id, parent_id, value, uncertainty_ns;
    uint32_t thread_index;
    SageTraceCategory category;
    SageTraceKind kind;
    SageTraceClockSource clock_source;
    int32_t status, native_execution;
    char name[SAGE_TRACE_NAME_CAPACITY];
} SageTraceEvent;
typedef struct SageTraceConfig {
    uint32_t abi_version, capacity;
    int32_t concurrent;
    uint64_t (*clock_ns)(void *); /* required, thread-safe, nonallocating/nonreentrant */
    void *clock_context;
    /* Optional host synchronization. Both or neither. Without pthreads,
     * concurrent capture requires these AND thread_id. IDs must be unique for
     * concurrent live threads. With pthreads a built-in mutex/lane registry is
     * used unless host callbacks are supplied. */
    void (*lock)(void *), (*unlock)(void *);
    void *lock_context;
    uint64_t (*thread_id)(void *);
    void *thread_context;
} SageTraceConfig;
typedef struct SageTraceStats {
    uint64_t recorded, overwritten, lane_drops, truncated_names, recorder_overhead_ns;
    uint64_t clock_anomalies;
    uint32_t retained, capacity, lanes, active_scopes;
    size_t allocated_bytes;
    int32_t thread_safe;
} SageTraceStats;
typedef struct SageTrace SageTrace;
typedef struct SageTraceScope {
    SageTrace *trace;
    SageTraceEvent event;
    uint64_t previous_scope;
} SageTraceScope;
struct SageAllocator;
SageTraceConfig sage_trace_config_default(void);
SageTrace *sage_trace_create(const SageTraceConfig *, const struct SageAllocator *);
SageResult sage_trace_destroy(SageTrace *); /* BUSY for open scopes/allocator monitors */
uint64_t sage_trace_now(const SageTrace *);
void sage_trace_set_frame(SageTrace *, uint64_t frame);
uint64_t sage_trace_parent(SageTrace *);
int32_t sage_trace_thread_safe(const SageTrace *);
SageResult sage_trace_record(SageTrace *, const SageTraceEvent *);
SageTraceScope sage_trace_begin(SageTrace *, SageTraceCategory, const char *name, uint64_t parent);
SageResult sage_trace_end(SageTraceScope *, SageResult status);
SageResult sage_trace_counter(SageTrace *, SageTraceCategory, const char *name, uint64_t value);
SageResult sage_trace_stats(SageTrace *, SageTraceStats *);
uint32_t sage_trace_read(SageTrace *, SageTraceEvent *, uint32_t max_events);
/* Chrome Trace JSON + loss/overhead metadata, snprintf length semantics.
 * Export after worker completion to avoid perturbing an active recording. */
size_t sage_trace_write_json(SageTrace *, char *out, size_t capacity);

typedef struct SageTraceAllocationStats {
    uint64_t live_bytes, peak_bytes, live_blocks, allocation_calls, failures, limit_bytes;
} SageTraceAllocationStats;
typedef struct SageTraceAllocator SageTraceAllocator;
SageTraceAllocator *sage_trace_allocator_create(SageTrace *, const struct SageAllocator *,
                                                const char *owner, uint64_t limit_bytes);
SageResult sage_trace_allocator_get(SageTraceAllocator *, struct SageAllocator *out);
SageResult sage_trace_allocator_stats(SageTraceAllocator *, SageTraceAllocationStats *out);
/* 0 disables; otherwise fail this absolute allocation-call ordinal. */
SageResult sage_trace_allocator_fail_at(SageTraceAllocator *, uint64_t call);
SageResult sage_trace_allocator_destroy(SageTraceAllocator *); /* BUSY reports live blocks */

/* Optional providers; bind/unbind while idle, before capture lifetime ends. */
struct SageProfiler;
struct SageJobPool;
struct SageVfs;
struct SageGpuDevice;
struct SageAssetManager;
struct SageApp;
void sage_profiler_set_trace(struct SageProfiler *, SageTrace *);
uint64_t sage_profiler_overwritten(const struct SageProfiler *);
SageResult sage_jobs_set_trace(struct SageJobPool *, SageTrace *);
void sage_vfs_set_trace(struct SageVfs *, SageTrace *);
typedef struct SageTraceGpuInfo {
    uint32_t abi_version, vendor_id, device_id, driver_version_raw, api_version_raw, device_type;
    uint64_t timestamp_serial, native_gpu_duration_ns;
} SageTraceGpuInfo;
/* Native Vulkan property integers; driver version encoding is vendor-specific.
 * No driver identity is inferred from the host OS or GPU marketing name. */
SageResult sage_gpu_trace_info(const struct SageGpuDevice *, SageTraceGpuInfo *, size_t size);
SageResult sage_gpu_set_trace(struct SageGpuDevice *, SageTrace *);
/* Diagnostic post-submit failure: backend submission still completes safely.
 * This exercises error propagation, not native device-loss recovery. */
SageResult sage_gpu_inject_submit_failure(struct SageGpuDevice *, SageResult);
void sage_asset_manager_set_trace(struct SageAssetManager *, SageTrace *);
SageResult sage_app_set_trace(struct SageApp *, SageTrace *);
#ifdef __cplusplus
}
#endif
#endif
