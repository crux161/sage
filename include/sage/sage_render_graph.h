/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_RENDER_GRAPH_H
#define SAGE_RENDER_GRAPH_H
#include "sage_gpu_ext.h"
#include "sage_trace.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_RENDER_GRAPH_ABI_VERSION 1u
typedef struct SageRenderGraph SageRenderGraph;
typedef uint64_t SageGraphResource;
typedef uint64_t SageGraphPass;
typedef enum SageGraphPassKind {
    SAGE_GRAPH_RASTER = 0,
    SAGE_GRAPH_COMPUTE = 1,
    SAGE_GRAPH_UPLOAD = 2,
    SAGE_GRAPH_EXTERNAL = 3
} SageGraphPassKind;
typedef enum SageGraphQueue {
    SAGE_GRAPH_GRAPHICS = 0,
    SAGE_GRAPH_COMPUTE_QUEUE = 1,
    SAGE_GRAPH_TRANSFER_QUEUE = 2
} SageGraphQueue;
#define SAGE_GRAPH_PERSISTENT (1u << 0)
#define SAGE_GRAPH_EXPORT (1u << 1)
#define SAGE_GRAPH_DISCARD_AFTER (1u << 0)
typedef SageResult (*SageGraphRecordFn)(SageRenderGraph *, SageGpuDevice *, void *);
typedef struct SageGraphConfig {
    uint32_t abi_version, max_passes, max_resources, max_uses, max_physical;
    uint64_t memory_budget_bytes; /* physical object estimates; native page commitment uses device
                                     budget */
    int32_t tiled_profile, forbid_recording_compiles;
    SageTrace *trace; /* borrowed, optional */
    uint64_t (*clock_ns)(void *);
    void *clock_context; /* optional submission/compile timing */
} SageGraphConfig;
typedef struct SageGraphAttachment {
    SageGraphResource resource;
    SageGpuLoadOp load;
    SageGpuStoreOp store;
    SageGpuClearValue clear;
} SageGraphAttachment;
typedef struct SageGraphStats {
    uint32_t passes, resources, physical, dependencies, barriers, reuses, load_continuations;
    uint64_t logical_bytes, physical_bytes, peak_physical_bytes, compile_ns, submit_ns,
        last_submission;
    uint64_t driver_committed_bytes, driver_peak_bytes, driver_allocations;
    int32_t compiled, executing;
} SageGraphStats;
SageGraphConfig sage_graph_config_default(void);
SageRenderGraph *sage_graph_create(SageGpuDevice *, const SageGraphConfig *, const SageAllocator *);
/* destroy drains the owning device; reset invalidates graph IDs, not caller-owned
 * imports. Physical allocations remain a bounded reusable pool until trim/destroy.
 * Never call reset/compile/trim or change bindings from a record callback. */
SageResult sage_graph_destroy(SageRenderGraph *);
SageResult sage_graph_reset(SageRenderGraph *);
SageResult sage_graph_trim(SageRenderGraph *); /* BUSY for pending submissions */
SageGraphResource sage_graph_buffer(SageRenderGraph *, const char *, const SageGpuBufferDesc *,
                                    uint32_t flags);
SageGraphResource sage_graph_texture(SageRenderGraph *, const char *, const SageGpuTextureDescEx *,
                                     uint32_t flags);
SageGraphResource sage_graph_import_buffer(SageRenderGraph *, const char *, SageGpuBuffer,
                                           uint32_t initial_access, int32_t defined);
SageGraphResource sage_graph_import_texture(SageRenderGraph *, const char *, SageGpuTexture,
                                            uint32_t initial_access, int32_t defined);
/* Atomic, allocation-free ping-pong rebinding while idle. Formats/dimensions,
 * size/usage/memory class must match the compiled resource contract. Every old
 * borrowed handle must outlive its last submission. Batch swaps are validated
 * against the final mapping; aliasing two logical imports is rejected. */
typedef struct SageGraphImportBinding {
    SageGraphResource resource;
    SageGpuBuffer buffer;
    SageGpuTexture texture;
    uint32_t initial_access;
    int32_t defined;
} SageGraphImportBinding;
SageResult sage_graph_bind_imports(SageRenderGraph *, const SageGraphImportBinding *,
                                   uint32_t count);
SageGraphPass sage_graph_pass(SageRenderGraph *, const char *, SageGraphPassKind, SageGraphQueue,
                              SageGraphRecordFn, void *);
/* Passes declare their logical order. RAW/WAR/WAW edges are derived, including
 * readers between writes; explicit dependencies may reorder independent passes.
 * Undefined reads, cycles, duplicate uses, incompatible usage masks and
 * read-after-discard are compile errors. Whole-resource hazards, no subresource
 * aliasing. Optional queues currently execute on the one graphics queue. */
SageResult sage_graph_use(SageRenderGraph *, SageGraphPass, SageGraphResource, uint32_t access,
                          uint32_t flags);
SageResult sage_graph_after(SageRenderGraph *, SageGraphPass after, SageGraphPass before);
SageResult sage_graph_raster(SageRenderGraph *, SageGraphPass, const SageGraphAttachment *colors,
                             uint32_t color_count, const SageGraphAttachment *depth);
SageResult sage_graph_export(SageRenderGraph *, SageGraphResource, uint32_t final_access);
/* External passes require an explicit same-queue contract and an acknowledge
 * call from their callback. Foreign queues/semaphores are unsupported. The host
 * remains responsible for accurately declaring native SDK side effects. */
SageResult sage_graph_external_contract(SageRenderGraph *, SageGraphPass,
                                        SageGraphQueue actual_queue);
SageResult sage_graph_external_acknowledge(SageRenderGraph *);
SageResult sage_graph_compile(SageRenderGraph *);
SageResult sage_graph_execute(SageRenderGraph *);
/* Borrowed handles. During recording access is checked against that pass's
 * declarations; outside recording only exported resources are accessible. */
SageGpuBuffer sage_graph_get_buffer(SageRenderGraph *, SageGraphResource);
SageGpuTexture sage_graph_get_texture(SageRenderGraph *, SageGraphResource);
SageGpuRenderPass sage_graph_get_render_pass(SageRenderGraph *, SageGraphPass);
void sage_graph_stats(const SageRenderGraph *, SageGraphStats *);
const char *sage_graph_error(const SageRenderGraph *);
/* Stable structural ordering of the JSON graph plan, lifetimes, dependency edges, physical reuse
 * and tile-store continuation warnings. Runtime timings/counters vary. snprintf length semantics.
 */
size_t sage_graph_write_json(const SageRenderGraph *, char *, size_t);
#ifdef __cplusplus
}
#endif
#endif
